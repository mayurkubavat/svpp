// =============================================================================
// tests/sim/svpp_uvm2020_hdl_backdoor_test.cpp
// End-to-end verification of:
//   - IEEE 1800.2-2020 §21 Native VPI/Kernel-backed `uvm_hdl_*` DPI backdoor
//     (WITHOUT `-DUVM_HDL_NO_DPI=1`)
//   - IEEE 1800.2-2020 §5-§18 Official unmodified Accellera UVM 2020.3.1
//     core phases, `uvm_init`/`run_test`, factory overrides, `uvm_config_db`,
//     `uvm_field_op` (copy/compare/pack/unpack), TLM ports/FIFOs,
//     sequence/sequencer/driver/monitor/scoreboard, and VPI-backed RAL backdoor
// =============================================================================

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/vpi/vpi.hpp"
#include "svpp/vpi/vpi_user.h"

extern "C" {
int uvm_hdl_check_path(const char* path);
int uvm_hdl_read(const char* path, p_vpi_vecval_vpi value);
int uvm_hdl_deposit(const char* path, const s_vpi_vecval_vpi* value);
int uvm_hdl_force(const char* path, const s_vpi_vecval_vpi* value);
int uvm_hdl_release(const char* path);
int uvm_hdl_release_and_read(const char* path, p_vpi_vecval_vpi value);
}

namespace {

[[nodiscard]] std::string FormatDiags(const svpp::frontend::CompileResult& res) {
  std::ostringstream ss;
  for (const auto& d : res.diagnostics.Diagnostics()) {
    ss << d.message << " (line " << d.span.line << ", col " << d.span.column << ")\n";
  }
  return ss.str();
}

[[nodiscard]] svpp::frontend::CompileResult CompileWithUvm2020(const std::string& tb_src,
                                                               const std::string& tb_name) {
  const std::filesystem::path uvm_dir = std::filesystem::path(SVPP_SHARE_DIR) / "uvm2020";
  const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_uvm2020_hdl_backdoor";
  std::filesystem::create_directories(tmp_dir);
  const auto tb_path = tmp_dir / tb_name;
  {
    std::ofstream out(tb_path);
    out << tb_src;
  }

  svpp::frontend::CompileOptions opts;
  opts.features.enable_crv = true;
  opts.include_dirs.push_back(uvm_dir);
  // Deliberately NO `UVM_HDL_NO_DPI` and NO `UVM_REGEX_NO_DPI`!
  std::vector<std::filesystem::path> files;
  files.push_back(uvm_dir / "uvm_pkg.sv");
  files.push_back(tb_path);
  return svpp::frontend::CompileFilesWithDiagnostics(files, opts);
}

[[nodiscard]] uint64_t ReadU64(const svpp::ir::SimDesign& design, const svpp::sim::Kernel& kernel,
                               std::string_view name) {
  const auto id = design.FindSignal(name);
  EXPECT_TRUE(id.has_value()) << "Missing signal: " << name;
  if (!id.has_value()) {
    return 0;
  }
  const auto val = kernel.State().ReadEffective(*id);
  EXPECT_TRUE(val.has_value()) << "Failed to read signal: " << name;
  return val ? val->ToU64().value_or(0) : 0;
}

struct ForceReleaseCounter {
  int force_hits = 0;
  int release_hits = 0;
};

PLI_INT32 OnForceCb(p_cb_data data) {
  auto* cnt = reinterpret_cast<ForceReleaseCounter*>(data->user_data);
  ++cnt->force_hits;
  return 0;
}

PLI_INT32 OnReleaseCb(p_cb_data data) {
  auto* cnt = reinterpret_cast<ForceReleaseCounter*>(data->user_data);
  ++cnt->release_hits;
  return 0;
}

// =============================================================================
// Clause 4: UVM-HDL-BACKDOOR-DPI
// =============================================================================

TEST(SvppUvm2020HdlBackdoorTest, UvmHdlBackdoorDirectCAbiOnRegsMemoriesAndSlices) {
  constexpr const char* kSrc = R"sv(
module dut_block;
  logic [31:0] ctrl_reg = 32'h0000_0000;
  logic [31:0] mem [0:3];
  logic [31:0] src_val = 32'h1111_2222;
  wire  [31:0] status_wire;
  assign status_wire = src_val;
  initial begin
    mem[0] = 32'h0;
    mem[1] = 32'h0;
    mem[2] = 32'hAAAA_5555;
    mem[3] = 32'h0;
    #20;
    $finish;
  end
endmodule

module top;
  dut_block u_dut();
endmodule
)sv";

  auto cr = svpp::frontend::CompileStringWithDiagnostics("uvm_hdl_c_abi.sv", kSrc);
  ASSERT_TRUE(cr.Ok() && cr.design.has_value()) << FormatDiags(cr);
  const auto& design = cr.design.value();

  svpp::sim::RunOptions cfg;
  cfg.max_time = 5;
  svpp::sim::Kernel kernel(design, cfg);
  svpp::vpi::VpiSession vpi(design, kernel);

  // Advance past initial time-0 assignments.
  auto st = kernel.Run();
  ASSERT_TRUE(st.has_value()) << st.error().Format();

  // Path checks (valid & invalid).
  EXPECT_EQ(uvm_hdl_check_path("top.u_dut.ctrl_reg"), 1);
  EXPECT_EQ(uvm_hdl_check_path("top.u_dut.mem[2]"), 1);
  EXPECT_EQ(uvm_hdl_check_path("top.u_dut.ctrl_reg[15:8]"), 1);
  EXPECT_EQ(uvm_hdl_check_path("top.u_dut.ctrl_reg[7]"), 1);
  EXPECT_EQ(uvm_hdl_check_path("top.u_dut.does_not_exist"), 0);

  // Deposit + read on register.
  s_vpi_vecval_vpi wv{.aval = 0xCAFE1234u, .bval = 0u};
  s_vpi_vecval_vpi rv{.aval = 0u, .bval = 0u};
  EXPECT_EQ(uvm_hdl_deposit("top.u_dut.ctrl_reg", &wv), 1);
  EXPECT_EQ(uvm_hdl_read("top.u_dut.ctrl_reg", &rv), 1);
  EXPECT_EQ(rv.aval, 0xCAFE1234u);
  EXPECT_EQ(rv.bval, 0u);

  // Part-select & bit-select deposit/read.
  s_vpi_vecval_vpi part_w{.aval = 0x000000ABu, .bval = 0u};
  s_vpi_vecval_vpi part_r{.aval = 0u, .bval = 0u};
  EXPECT_EQ(uvm_hdl_deposit("top.u_dut.ctrl_reg[15:8]", &part_w), 1);
  EXPECT_EQ(uvm_hdl_read("top.u_dut.ctrl_reg[15:8]", &part_r), 1);
  EXPECT_EQ(part_r.aval, 0xABu);
  EXPECT_EQ(uvm_hdl_read("top.u_dut.ctrl_reg", &rv), 1);
  EXPECT_EQ(rv.aval, 0xCAFEAB34u);

  s_vpi_vecval_vpi bit_w{.aval = 1u, .bval = 0u};
  s_vpi_vecval_vpi bit_r{.aval = 0u, .bval = 0u};
  EXPECT_EQ(uvm_hdl_deposit("top.u_dut.ctrl_reg[7]", &bit_w), 1);
  EXPECT_EQ(uvm_hdl_read("top.u_dut.ctrl_reg[7]", &bit_r), 1);
  EXPECT_EQ(bit_r.aval, 1u);

  // Memory element deposit/read.
  s_vpi_vecval_vpi mem_r{.aval = 0u, .bval = 0u};
  EXPECT_EQ(uvm_hdl_read("top.u_dut.mem[2]", &mem_r), 1);
  EXPECT_EQ(mem_r.aval, 0xAAAA5555u);
  s_vpi_vecval_vpi mem_w{.aval = 0x55AA1357u, .bval = 0u};
  EXPECT_EQ(uvm_hdl_deposit("top.u_dut.mem[2]", &mem_w), 1);
  EXPECT_EQ(uvm_hdl_read("top.u_dut.mem[2]", &mem_r), 1);
  EXPECT_EQ(mem_r.aval, 0x55AA1357u);

  // Force + release_and_read on continuous-assign wire with VPI cbForce/cbRelease verification.
  ForceReleaseCounter fr_cnt;
  vpiHandle wire_h = vpi_handle_by_name("top.u_dut.status_wire", nullptr);
  ASSERT_NE(wire_h, nullptr);
  s_cb_data cb_f{};
  cb_f.reason = cbForce;
  cb_f.obj = wire_h;
  cb_f.cb_rtn = OnForceCb;
  cb_f.user_data = reinterpret_cast<PLI_BYTE8*>(&fr_cnt);
  ASSERT_NE(vpi_register_cb(&cb_f), nullptr);
  s_cb_data cb_r{};
  cb_r.reason = cbRelease;
  cb_r.obj = wire_h;
  cb_r.cb_rtn = OnReleaseCb;
  cb_r.user_data = reinterpret_cast<PLI_BYTE8*>(&fr_cnt);
  ASSERT_NE(vpi_register_cb(&cb_r), nullptr);

  s_vpi_vecval_vpi fw{.aval = 0xDEAD00FFu, .bval = 0u};
  s_vpi_vecval_vpi fr{.aval = 0u, .bval = 0u};
  EXPECT_EQ(uvm_hdl_force("top.u_dut.status_wire", &fw), 1);
  EXPECT_EQ(uvm_hdl_read("top.u_dut.status_wire", &fr), 1);
  EXPECT_EQ(fr.aval, 0xDEAD00FFu);

  s_vpi_vecval_vpi rel_r{.aval = 0u, .bval = 0u};
  EXPECT_EQ(uvm_hdl_release_and_read("top.u_dut.status_wire", &rel_r), 1);
  EXPECT_EQ(rel_r.aval, 0x11112222u);
  EXPECT_EQ(fr_cnt.force_hits, 1);
  EXPECT_EQ(fr_cnt.release_hits, 1);
}

TEST(SvppUvm2020HdlBackdoorTest, UvmHdlBackdoorDpiFromSystemVerilogWithoutNoDpiMacro) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
module dut_sram;
  logic [31:0] cfg_reg = 32'h0000_0001;
  logic [31:0] mem [0:3];
  logic [31:0] drv = 32'h3333_4444;
  wire  [31:0] mon_net;
  assign mon_net = drv;
  initial begin
    mem[0] = 32'h0;
    mem[1] = 32'h1234_0001;
    mem[2] = 32'h0;
    mem[3] = 32'h0;
  end
endmodule

module top;
  import uvm_pkg::*;
  dut_sram u_sram();
  int ok_check = 0;
  int ok_deposit = 0;
  int ok_mem = 0;
  int ok_force = 0;
  int ok_force_time = 0;

  initial begin
    automatic uvm_hdl_data_t rval = '0;
    #2;
    ok_check = (uvm_hdl_check_path("top.u_sram.cfg_reg") == 1 &&
                uvm_hdl_check_path("top.u_sram.missing_sig") == 0);

    if (uvm_hdl_deposit("top.u_sram.cfg_reg", 32'hABCD_9876) &&
        uvm_hdl_read("top.u_sram.cfg_reg", rval) &&
        rval[31:0] == 32'hABCD_9876) begin
      ok_deposit = 1;
    end

    if (uvm_hdl_deposit("top.u_sram.mem[1]", 32'h7788_99AA) &&
        uvm_hdl_read("top.u_sram.mem[1]", rval) &&
        rval[31:0] == 32'h7788_99AA) begin
      ok_mem = 1;
    end

    if (uvm_hdl_force("top.u_sram.mon_net", 32'hFACE_B00C) &&
        uvm_hdl_read("top.u_sram.mon_net", rval) &&
        rval[31:0] == 32'hFACE_B00C &&
        uvm_hdl_release_and_read("top.u_sram.mon_net", rval) &&
        rval[31:0] == 32'h3333_4444) begin
      ok_force = 1;
    end

    uvm_hdl_force_time("top.u_sram.mon_net", 32'h5566_7788, 5);
    if (uvm_hdl_read("top.u_sram.mon_net", rval) && rval[31:0] == 32'h3333_4444) begin
      ok_force_time = 1;
    end
    $finish;
  end
endmodule
)sv";

  auto cr = CompileWithUvm2020(kSrc, "uvm_hdl_sv_dpi.sv");
  ASSERT_TRUE(cr.Ok() && cr.design.has_value()) << FormatDiags(cr);
  const auto& design = cr.design.value();

  svpp::sim::Kernel kernel(design);
  svpp::vpi::VpiSession vpi(design, kernel);

  auto st = kernel.Run();
  ASSERT_TRUE(st.has_value()) << st.error().Format();
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_check"), 1u);
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_deposit"), 1u);
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_mem"), 1u);
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_force"), 1u);
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_force_time"), 1u);
}

// =============================================================================
// Clause 5: UVM-1800-2-2020-CORE
// =============================================================================

TEST(SvppUvm2020HdlBackdoorTest, Uvm2020CorePhasesFactoryConfigFieldOpTlmAndRalBackdoor) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"

interface reg_bus_if(input logic clk);
  logic        wr_en;
  logic [7:0]  addr;
  logic [31:0] wdata;
  logic [31:0] rdata;
endinterface

module dut_regs(
  input  logic        clk,
  input  logic        wr_en,
  input  logic [7:0]  addr,
  input  logic [31:0] wdata,
  output logic [31:0] rdata
);
  logic [31:0] ctrl_reg = 32'h0;
  logic [31:0] data_reg = 32'h0;
  logic [31:0] mem [0:3];
  always_ff @(posedge clk) begin
    if (wr_en) begin
      if (addr == 8'h00) ctrl_reg <= wdata;
      else if (addr == 8'h04) data_reg <= wdata;
      else if (addr < 8'h10) mem[addr[3:2]] <= wdata;
    end
  end
  assign rdata = (addr == 8'h00) ? ctrl_reg :
                 (addr == 8'h04) ? data_reg : mem[addr[3:2]];
endmodule

package uvm2020_core_tb_pkg;
  import uvm_pkg::*;

  class bus_txn extends uvm_sequence_item;
    bit [7:0]  addr;
    bit [31:0] data;
    `uvm_object_utils_begin(bus_txn)
      `uvm_field_int(addr, UVM_ALL_ON)
      `uvm_field_int(data, UVM_ALL_ON)
    `uvm_object_utils_end
    function new(string name = "bus_txn");
      super.new(name);
    endfunction
  endclass

  class bus_txn_override extends bus_txn;
    `uvm_object_utils(bus_txn_override)
    function new(string name = "bus_txn_override");
      super.new(name);
    endfunction
  endclass

  class bus_write_seq extends uvm_sequence #(bus_txn);
    `uvm_object_utils(bus_write_seq)
    int count = 2;
    function new(string name = "bus_write_seq");
      super.new(name);
    endfunction
    task body();
      bus_txn req;
      for (int i = 0; i < count; i++) begin
        req = bus_txn::type_id::create($sformatf("req_%0d", i));
        start_item(req);
        req.addr = (i == 0) ? 8'h00 : 8'h04;
        req.data = (i == 0) ? 32'hCAFE_0001 : 32'hBEEF_0002;
        finish_item(req);
      end
    endtask
  endclass

  class bus_driver extends uvm_driver #(bus_txn);
    `uvm_component_utils(bus_driver)
    virtual reg_bus_if vif;
    function new(string name = "bus_driver", uvm_component parent = null);
      super.new(name, parent);
    endfunction
    function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      if (!uvm_config_db#(virtual reg_bus_if)::get(this, "", "vif", vif))
        `uvm_fatal("DRV", "missing virtual reg_bus_if")
    endfunction
    task run_phase(uvm_phase phase);
      bus_txn tr;
      forever begin
        seq_item_port.get_next_item(tr);
        @(posedge vif.clk);
        vif.wr_en <= 1'b1;
        vif.addr  <= tr.addr;
        vif.wdata <= tr.data;
        @(posedge vif.clk);
        vif.wr_en <= 1'b0;
        seq_item_port.item_done();
      end
    endtask
  endclass

  class bus_monitor extends uvm_monitor;
    `uvm_component_utils(bus_monitor)
    virtual reg_bus_if vif;
    uvm_analysis_port #(bus_txn) ap;
    function new(string name = "bus_monitor", uvm_component parent = null);
      super.new(name, parent);
    endfunction
    function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      ap = new("ap", this);
      if (!uvm_config_db#(virtual reg_bus_if)::get(this, "", "vif", vif))
        `uvm_fatal("MON", "missing virtual reg_bus_if")
    endfunction
    task run_phase(uvm_phase phase);
      forever begin
        @(posedge vif.clk);
        if (vif.wr_en) begin
          bus_txn obs = bus_txn::type_id::create("obs");
          obs.addr = vif.addr;
          obs.data = vif.wdata;
          ap.write(obs);
        end
      end
    endtask
  endclass

  class bus_scoreboard extends uvm_scoreboard;
    `uvm_component_utils(bus_scoreboard)
    uvm_analysis_imp #(bus_txn, bus_scoreboard) imp;
    int seen_count = 0;
    bit [31:0] seen_sum = 0;
    string seen_type = "";
    function new(string name = "bus_scoreboard", uvm_component parent = null);
      super.new(name, parent);
    endfunction
    function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      imp = new("imp", this);
    endfunction
    function void write(bus_txn t);
      seen_count++;
      seen_sum = seen_sum + t.data;
      seen_type = t.get_type_name();
    endfunction
  endclass

  class core_uvm2020_test extends uvm_test;
    `uvm_component_utils(core_uvm2020_test)
    uvm_sequencer #(bus_txn) sqr;
    bus_driver drv;
    bus_monitor mon;
    bus_scoreboard sb;
    uvm_tlm_analysis_fifo #(bus_txn) fifo;
    int cfg_count = 0;
    bit phase_mask_build = 0;
    bit phase_mask_connect = 0;
    bit phase_mask_run = 0;
    bit phase_mask_check = 0;
    bit phase_mask_report = 0;
    bit field_op_ok = 0;
    bit backdoor_ok = 0;
    int fifo_items = 0;

    function new(string name = "core_uvm2020_test", uvm_component parent = null);
      super.new(name, parent);
    endfunction

    function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      phase_mask_build = 1;
      bus_txn::type_id::set_type_override(bus_txn_override::get_type());
      if (!uvm_config_db#(int)::get(this, "", "tx_count", cfg_count))
        `uvm_fatal("CFG", "missing tx_count")
      sqr  = uvm_sequencer#(bus_txn)::type_id::create("sqr", this);
      drv  = bus_driver::type_id::create("drv", this);
      mon  = bus_monitor::type_id::create("mon", this);
      sb   = bus_scoreboard::type_id::create("sb", this);
      fifo = new("fifo", this);
    endfunction

    function void connect_phase(uvm_phase phase);
      super.connect_phase(phase);
      phase_mask_connect = 1;
      drv.seq_item_port.connect(sqr.seq_item_export);
      mon.ap.connect(sb.imp);
      mon.ap.connect(fifo.analysis_export);
    endfunction

    task run_phase(uvm_phase phase);
      bus_write_seq seq;
      bus_txn a, b, c;
      bit unsigned bits[];
      uvm_hdl_data_t rval;
      phase.raise_objection(this);
      phase_mask_run = 1;

      // Exercise UVM 2020 uvm_field_op: copy (uvm_copier), compare (uvm_comparer),
      // pack/unpack (uvm_packer).
      a = bus_txn::type_id::create("a");
      a.addr = 8'h3A;
      a.data = 32'h0123_4567;
      b = bus_txn::type_id::create("b");
      b.copy(a);
      c = bus_txn::type_id::create("c");
      void'(a.pack(bits));
      void'(c.unpack(bits));
      field_op_ok = (a.get_type_name() == "bus_txn_override") && b.compare(a) &&
                    (c.addr == 8'h3A) && (c.data == 32'h0123_4567);

      // Run sequence -> sequencer -> driver -> DUT -> monitor -> scoreboard + TLM FIFO.
      seq = bus_write_seq::type_id::create("seq");
      seq.count = cfg_count;
      seq.start(sqr);
      #20;
      fifo_items = fifo.used();

      // VPI/DPI-backed RAL backdoor read & deposit on live RTL DUT registers.
      if (uvm_hdl_check_path("top.u_dut.ctrl_reg") &&
          uvm_hdl_read("top.u_dut.ctrl_reg", rval) &&
          rval[31:0] == 32'hCAFE_0001 &&
          uvm_hdl_deposit("top.u_dut.data_reg", 32'hDEAD_BEEF) &&
          uvm_hdl_read("top.u_dut.data_reg", rval) &&
          rval[31:0] == 32'hDEAD_BEEF) begin
        backdoor_ok = 1;
      end

      phase.drop_objection(this);
    endtask

    function void check_phase(uvm_phase phase);
      super.check_phase(phase);
      phase_mask_check = 1;
      if (!field_op_ok || !backdoor_ok || sb.seen_count != 2 || fifo_items != 2 ||
          sb.seen_type != "bus_txn_override") begin
        `uvm_error("CHECK", $sformatf("failed: field=%0d bd=%0d sb=%0d fifo=%0d type=%s",
                                      field_op_ok, backdoor_ok, sb.seen_count, fifo_items,
                                      sb.seen_type))
      end
    endfunction

    function void report_phase(uvm_phase phase);
      super.report_phase(phase);
      phase_mask_report = 1;
      `uvm_info("UVM2020_OK",
                $sformatf("phases=%0d%0d%0d%0d%0d field=%0d bd=%0d sb=%0d fifo=%0d",
                          phase_mask_build, phase_mask_connect, phase_mask_run,
                          phase_mask_check, phase_mask_report, field_op_ok,
                          backdoor_ok, sb.seen_count, fifo_items),
                UVM_LOW)
    endfunction
  endclass
endpackage

module top;
  import uvm_pkg::*;
  import uvm2020_core_tb_pkg::*;

  logic clk = 0;
  always #5 clk = ~clk;

  reg_bus_if bus_if(clk);
  dut_regs u_dut(
    .clk(clk),
    .wr_en(bus_if.wr_en),
    .addr(bus_if.addr),
    .wdata(bus_if.wdata),
    .rdata(bus_if.rdata)
  );

  initial begin
    uvm_config_db#(virtual reg_bus_if)::set(null, "*", "vif", bus_if);
    uvm_config_db#(int)::set(null, "*", "tx_count", 2);
    run_test("core_uvm2020_test");
  end
endmodule
)sv";

  auto cr = CompileWithUvm2020(kSrc, "uvm2020_core_e2e.sv");
  ASSERT_TRUE(cr.Ok() && cr.design.has_value()) << FormatDiags(cr);
  const auto& design = cr.design.value();

  svpp::sim::Kernel kernel(design);
  svpp::vpi::VpiSession vpi(design, kernel);

  auto st = kernel.Run();
  ASSERT_TRUE(st.has_value()) << st.error().Format();
  const std::string& output = st->stdout_text;

  EXPECT_NE(output.find("Accellera:1800.2:UVM:2020.3.1"), std::string::npos) << output;
  EXPECT_NE(output.find("UVM2020_OK"), std::string::npos) << output;
  EXPECT_NE(output.find("phases=11111 field=1 bd=1 sb=2 fifo=2"), std::string::npos) << output;
  EXPECT_NE(output.find("UVM_ERROR :    0"), std::string::npos) << output;
  EXPECT_NE(output.find("UVM_FATAL :    0"), std::string::npos) << output;
  EXPECT_EQ(ReadU64(design, kernel, "top.u_dut.ctrl_reg"), 0xCAFE0001u);
  EXPECT_EQ(ReadU64(design, kernel, "top.u_dut.data_reg"), 0xDEADBEEFu);
}

TEST(SvppUvm2020HdlBackdoorTest, BitSliceForceReleaseAndDrivenPlaneDepositRmw) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ps
module sub(input logic clk, input logic [3:0] lo_in, output logic [15:0] reg_val);
  always @(posedge clk) reg_val[3:0] <= lo_in;
  initial reg_val = 16'h1234;
endmodule

module tb;
  import "DPI-C" function int uvm_hdl_force(string path, input logic [1023:0] value);
  import "DPI-C" function int uvm_hdl_deposit(string path, input logic [1023:0] value);
  import "DPI-C" function int uvm_hdl_release(string path);
  import "DPI-C" function int uvm_hdl_release_and_read(string path, output logic [1023:0] value);
  import "DPI-C" function int uvm_hdl_read(string path, output logic [1023:0] value);

  logic clk = 0;
  logic [3:0] lo_in = 4'h9;
  logic [15:0] reg_val;
  logic [1023:0] rdata;

  sub u_sub(.clk(clk), .lo_in(lo_in), .reg_val(reg_val));

  initial begin
    #1;
    // Force only [7:4] = 4'hA; RTL clock edge must still update sibling [3:0] = 4'h9.
    void'(uvm_hdl_force("tb.u_sub.reg_val[7:4]", 1024'hA));
    #4 clk = 1;
    #5 clk = 0;
    void'(uvm_hdl_read("tb.u_sub.reg_val[7:4]", rdata));
    $display("F1 slice=%h full=%04h", rdata[3:0], reg_val);

    // Deposit onto sibling slice [3:0] = 4'h5 while [7:4] is forced to 4'hA.
    // Driven plane of [7:4] MUST remain 4'h3 (not 4'hA) when [7:4] is later released!
    void'(uvm_hdl_deposit("tb.u_sub.reg_val[3:0]", 1024'h5));
    #1;
    $display("D1 full=%04h", reg_val);

    void'(uvm_hdl_release_and_read("tb.u_sub.reg_val[7:4]", rdata));
    #1;
    $display("R1 rel=%h full=%04h", rdata[3:0], reg_val);
    $finish;
  end
endmodule
)sv";

  auto cr = svpp::frontend::CompileString("p2_4a_bitslice_rmw.sv", std::string(kSv));
  ASSERT_TRUE(cr.has_value()) << cr.error().Format();

  // Path 1: Kernel native uvm_runtime DPI bridge (no VpiSession).
  {
    svpp::sim::Kernel kernel(*cr);
    auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_NE(res->stdout_text.find("F1 slice=a full=12a9\n"), std::string::npos)
        << res->stdout_text;
    EXPECT_NE(res->stdout_text.find("D1 full=12a5\n"), std::string::npos) << res->stdout_text;
    EXPECT_NE(res->stdout_text.find("R1 rel=3 full=1235\n"), std::string::npos) << res->stdout_text;
  }

  // Path 2: VPI-backed UVM HDL bridge (`VpiSession` / `vpi_uvm_hdl.cpp`).
  {
    svpp::sim::Kernel kernel(*cr);
    svpp::vpi::VpiSession vpi(*cr, kernel);
    auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_NE(res->stdout_text.find("F1 slice=a full=12a9\n"), std::string::npos)
        << res->stdout_text;
    EXPECT_NE(res->stdout_text.find("D1 full=12a5\n"), std::string::npos) << res->stdout_text;
    EXPECT_NE(res->stdout_text.find("R1 rel=3 full=1235\n"), std::string::npos) << res->stdout_text;
  }
}

TEST(SvppUvm2020HdlBackdoorTest, UnpackedArrayElemForceReleaseUvmHdlAndVpi) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ps
module mem_dut(input logic clk, input logic we, input logic [7:0] wdata, output logic [7:0] obs3);
  logic [7:0] mem [0:7];
  initial for (int i = 0; i < 8; i++) mem[i] = 8'h10 + i[7:0];
  always @(posedge clk) if (we) mem[3] <= wdata;
  assign obs3 = mem[3];
endmodule

module tb;
  import "DPI-C" function int uvm_hdl_deposit(string path, input logic [1023:0] value);
  import "DPI-C" function int uvm_hdl_force(string path, input logic [1023:0] value);
  import "DPI-C" function int uvm_hdl_release_and_read(string path, output logic [1023:0] value);
  import "DPI-C" function int uvm_hdl_read(string path, output logic [1023:0] value);

  logic clk = 0, we = 0;
  logic [7:0] wdata = 8'hEE;
  logic [7:0] obs3;
  logic [1023:0] rdata;

  mem_dut u_mem(.clk(clk), .we(we), .wdata(wdata), .obs3(obs3));

  initial begin
    #1;
    void'(uvm_hdl_deposit("tb.u_mem.mem[3]", 1024'h5A));
    #1;
    void'(uvm_hdl_read("tb.u_mem.mem[3]", rdata));
    $display("A1 r=%02h obs=%02h", rdata[7:0], obs3);

    void'(uvm_hdl_force("tb.u_mem.mem[3]", 1024'hA5));
    we = 1;
    #4 clk = 1;
    #5 clk = 0;
    #1;
    $display("A2 m3=%02h obs=%02h", u_mem.mem[3], obs3);

    // Release restores the RTL-written driven value (8'hEE) and triggers fanout to obs3.
    void'(uvm_hdl_release_and_read("tb.u_mem.mem[3]", rdata));
    #1;
    $display("A3 rel=%02h m3=%02h obs=%02h", rdata[7:0], u_mem.mem[3], obs3);
    $finish;
  end
endmodule
)sv";

  auto cr = svpp::frontend::CompileString("p2_4b_arr_force.sv", std::string(kSv));
  ASSERT_TRUE(cr.has_value()) << cr.error().Format();

  // Path 1: Kernel native uvm_runtime DPI bridge.
  {
    svpp::sim::Kernel kernel(*cr);
    auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_NE(res->stdout_text.find("A1 r=5a obs=5a\n"), std::string::npos) << res->stdout_text;
    EXPECT_NE(res->stdout_text.find("A2 m3=a5 obs=a5\n"), std::string::npos) << res->stdout_text;
    EXPECT_NE(res->stdout_text.find("A3 rel=ee m3=ee obs=ee\n"), std::string::npos)
        << res->stdout_text;
  }

  // Path 2: VPI-backed UVM HDL bridge (`VpiSession`).
  {
    svpp::sim::Kernel kernel(*cr);
    svpp::vpi::VpiSession vpi(*cr, kernel);
    auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_NE(res->stdout_text.find("A1 r=5a obs=5a\n"), std::string::npos) << res->stdout_text;
    EXPECT_NE(res->stdout_text.find("A2 m3=a5 obs=a5\n"), std::string::npos) << res->stdout_text;
    EXPECT_NE(res->stdout_text.find("A3 rel=ee m3=ee obs=ee\n"), std::string::npos)
        << res->stdout_text;
  }

  // Path 3: Direct IEEE 1800 §37 VPI `vpi_handle_by_name("tb.u_mem.mem[3]")` + `vpi_put_value`
  // with `vpiForceFlag` and `vpiReleaseFlag` on `kArrayWord`.
  {
    constexpr std::string_view kVpiSv = R"sv(
`timescale 1ns/1ps
module top;
  logic [7:0] mem [0:3];
  logic [7:0] obs2;
  assign obs2 = mem[2];
  initial begin
    mem[2] = 8'h11;
    #5;
    mem[2] = 8'h77;
    #10;
    $finish;
  end
endmodule
)sv";
    auto vcr = svpp::frontend::CompileString("p2_4b_vpi_karrayword.sv", std::string(kVpiSv));
    ASSERT_TRUE(vcr.has_value()) << vcr.error().Format();
    svpp::sim::Kernel kernel(*vcr);
    svpp::vpi::VpiSession vpi(*vcr, kernel);

    ASSERT_TRUE(kernel.RunUntil(1000u).has_value());
    vpiHandle elem_h = vpi_handle_by_name("top.mem[2]", nullptr);
    ASSERT_NE(elem_h, nullptr);
    EXPECT_EQ(vpi_get(vpiType, elem_h), vpiMemoryWord);

    s_vpi_value fv{};
    fv.format = vpiIntVal;
    fv.value.integer = 0xCC;
    ASSERT_NE(vpi_put_value(elem_h, &fv, nullptr, vpiForceFlag), nullptr);

    // Advance past `mem[2] = 8'h77` at t=5ns; force must hold 0xCC.
    ASSERT_TRUE(kernel.RunUntil(7000u).has_value());
    s_vpi_value rv{};
    rv.format = vpiIntVal;
    vpi_get_value(elem_h, &rv);
    EXPECT_EQ(rv.value.integer, 0xCC);
    EXPECT_EQ(ReadU64(*vcr, kernel, "top.obs2"), 0xCCu);

    // Release must restore the driven value (0x77) and wake combinational fanout `obs2`.
    ASSERT_NE(vpi_put_value(elem_h, nullptr, nullptr, vpiReleaseFlag), nullptr);
    ASSERT_TRUE(kernel.RunUntil(8000u).has_value());
    vpi_get_value(elem_h, &rv);
    EXPECT_EQ(rv.value.integer, 0x77);
    EXPECT_EQ(ReadU64(*vcr, kernel, "top.obs2"), 0x77u);
    (void)vpi_release_handle(elem_h);
  }
}

TEST(SvppUvm2020HdlBackdoorTest, ForcedUnpackedArrayElemScalarVsParallelParity) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ps
module lane(input logic clk, input logic [7:0] d_in, output logic [7:0] y_out,
            output logic [7:0] mid_out);
  logic [7:0] mem [0:3];
  initial begin
    mem[0] = 8'h12; mem[1] = 8'h34; mem[2] = 8'h56; mem[3] = 8'h78;
  end
  always @(posedge clk) begin
    // Blocking slice write followed by immediate read in the same process:
    // under an active force on mem[2], mid_out MUST observe the forced value,
    // while the driven plane updates only [3:0] (preserving driven [7:4] = 4'h5).
    mem[2][3:0] = d_in[3:0];
    mid_out     = mem[2];
    y_out      <= mem[2];
  end
endmodule

module tb;
  import "DPI-C" function int uvm_hdl_force(string path, input logic [1023:0] value);
  import "DPI-C" function int uvm_hdl_release_and_read(string path, output logic [1023:0] value);

  logic clk = 0;
  logic [7:0] d_in = 8'h09;
  logic [7:0] y0, m0, y1, m1;
  logic [1023:0] rdata;

  lane u0(.clk(clk), .d_in(d_in), .y_out(y0), .mid_out(m0));
  lane u1(.clk(clk), .d_in(d_in), .y_out(y1), .mid_out(m1));

  initial begin
    #1;
    void'(uvm_hdl_force("tb.u0.mem[2]", 1024'hA3));
    #4 clk = 1;
    #5 clk = 0;
    $display("FORCED m0=%02h y0=%02h m1=%02h y1=%02h", m0, y0, m1, y1);
    void'(uvm_hdl_release_and_read("tb.u0.mem[2]", rdata));
    #1;
    $display("RELEASED rel=%02h u0=%02h u1=%02h", rdata[7:0], u0.mem[2], u1.mem[2]);
    $finish;
  end
endmodule
)sv";

  auto cr = svpp::frontend::CompileString("p2_4b_parallel_parity.sv", std::string(kSv));
  ASSERT_TRUE(cr.has_value()) << cr.error().Format();

  svpp::sim::Kernel k_scalar(*cr,
                             svpp::sim::RunOptions{.backend = svpp::sim::BackendKind::kCpuScalar});
  auto r_scalar = k_scalar.Run();
  ASSERT_TRUE(r_scalar.has_value()) << r_scalar.error().Format();

  svpp::sim::Kernel k_parallel(
      *cr, svpp::sim::RunOptions{.backend = svpp::sim::BackendKind::kCpuParallel, .threads = 4u});
  auto r_parallel = k_parallel.Run();
  ASSERT_TRUE(r_parallel.has_value()) << r_parallel.error().Format();

  EXPECT_EQ(r_parallel->stdout_text, r_scalar->stdout_text);
  EXPECT_NE(r_scalar->stdout_text.find("FORCED m0=a3 y0=a3 m1=59 y1=59\n"), std::string::npos)
      << r_scalar->stdout_text;
  EXPECT_NE(r_scalar->stdout_text.find("RELEASED rel=59 u0=59 u1=59\n"), std::string::npos)
      << r_scalar->stdout_text;
}

// =============================================================================
// S-15: Multi-dimensional packed vector slicing in kernel-backed uvm_hdl_*
// =============================================================================

TEST(SvppUvm2020HdlBackdoorTest, UvmHdlMultiDimPacked2DAnd3DReadDepositForceRelease) {
  constexpr const char* kSrc = R"sv(
module top;
  typedef logic [1023:0] uvm_hdl_data_t;
  import "DPI-C" context function int uvm_hdl_check_path(string path);
  import "DPI-C" context function int uvm_hdl_read(string path, output uvm_hdl_data_t value);
  import "DPI-C" context function int uvm_hdl_deposit(string path, uvm_hdl_data_t value);
  import "DPI-C" context function int uvm_hdl_force(string path, uvm_hdl_data_t value);
  import "DPI-C" context function int uvm_hdl_release(string path);
  import "DPI-C" context function int uvm_hdl_release_and_read(string path,
                                                               inout uvm_hdl_data_t value);

  logic [3:0][31:0]      mem;
  logic [3:0][31:0]      src_wmem;
  wire  [3:0][31:0]      wmem;
  assign wmem = src_wmem;
  logic [1:0][3:0][7:0]  p;

  int ok_check_2d = 0;
  int ok_read_2d = 0;
  int ok_deposit_2d = 0;
  int ok_force_deposit_sib = 0;
  int ok_force_2d = 0;
  int ok_3d = 0;

  initial begin
    automatic uvm_hdl_data_t rval = '0;

    mem[0] = 32'h1111_0000;
    mem[1] = 32'h2222_0001;
    mem[2] = 32'h3333_AB02;
    mem[3] = 32'h4444_0003;

    src_wmem[0] = 32'h0101_0101;
    src_wmem[1] = 32'h0202_AA02;
    src_wmem[2] = 32'h0303_0303;
    src_wmem[3] = 32'h0404_0404;

    p[0] = 32'h0102_0304;
    p[1] = 32'hA1B2_C3D4;
    #1;

    // 1. Path checks on 2D packed vector (valid + invalid/OOB/too-deep/intermediate slice).
    ok_check_2d = (uvm_hdl_check_path("top.mem") == 1 &&
                   uvm_hdl_check_path("top.mem[2]") == 1 &&
                   uvm_hdl_check_path("top.mem[2][7]") == 1 &&
                   uvm_hdl_check_path("top.mem[2][15:8]") == 1 &&
                   uvm_hdl_check_path("top.mem[2][8+:8]") == 1 &&
                   uvm_hdl_check_path("top.mem[2][15-:8]") == 1 &&
                   uvm_hdl_check_path("top.mem[3:1]") == 1 &&
                   uvm_hdl_check_path("top.mem[1+:2]") == 1 &&
                   uvm_hdl_check_path("top.mem[2-:2]") == 1 &&
                   uvm_hdl_check_path("top.mem[4]") == 0 &&
                   uvm_hdl_check_path("top.mem[-1]") == 0 &&
                   uvm_hdl_check_path("top.mem[2][32]") == 0 &&
                   uvm_hdl_check_path("top.mem[2][-1]") == 0 &&
                   uvm_hdl_check_path("top.mem[2][32:8]") == 0 &&
                   uvm_hdl_check_path("top.mem[2][28+:8]") == 0 &&
                   uvm_hdl_check_path("top.mem[2][3-:8]") == 0 &&
                   uvm_hdl_check_path("top.mem[2][8+:0]") == 0 &&
                   uvm_hdl_check_path("top.mem[2][8:15]") == 0 &&
                   uvm_hdl_check_path("top.mem[1:3]") == 0 &&
                   uvm_hdl_check_path("top.mem[2][8+ : 8]") == 0 &&
                   uvm_hdl_check_path("top.mem[2][15- : 8]") == 0 &&
                   uvm_hdl_check_path("top.mem[2][7][0]") == 0 &&
                   uvm_hdl_check_path("top.mem[2:1][7]") == 0 &&
                   uvm_hdl_check_path("top.mem[2:1][7:0]") == 0);

    // 2. Reads on 2D packed vector elements, bit-select, part-select, +/-:, and outer range.
    if (uvm_hdl_read("top.mem[2]", rval) && rval[31:0] == 32'h3333_AB02 &&
        uvm_hdl_read("top.mem[2][15:8]", rval) && rval[7:0] == 8'hAB &&
        uvm_hdl_read("top.mem[2][8+:8]", rval) && rval[7:0] == 8'hAB &&
        uvm_hdl_read("top.mem[2][15-:8]", rval) && rval[7:0] == 8'hAB &&
        uvm_hdl_read("top.mem[2][9]", rval) && rval[0] == 1'b1 &&
        uvm_hdl_read("top.mem[2][10]", rval) && rval[0] == 1'b0 &&
        uvm_hdl_read("top.mem[2:1]", rval) && rval[63:0] == 64'h3333_AB02_2222_0001 &&
        uvm_hdl_read("top.mem[4]", rval) == 0) begin
      ok_read_2d = 1;
    end

    // 3. Partial slice deposit must update target without corrupting sibling elements.
    if (uvm_hdl_deposit("top.mem[2][15:8]", 8'hCD) &&
        uvm_hdl_read("top.mem[2]", rval) && rval[31:0] == 32'h3333_CD02 &&
        mem[0] == 32'h1111_0000 && mem[1] == 32'h2222_0001 && mem[3] == 32'h4444_0003 &&
        uvm_hdl_deposit("top.mem[2][0]", 1'b1) &&
        mem[2] == 32'h3333_CD03 &&
        uvm_hdl_deposit("top.mem[1]", 32'hDEAD_BEEF) &&
        mem[0] == 32'h1111_0000 && mem[1] == 32'hDEAD_BEEF &&
        mem[2] == 32'h3333_CD03 && mem[3] == 32'h4444_0003 &&
        uvm_hdl_deposit("top.mem[4]", 32'h1) == 0) begin
      ok_deposit_2d = 1;
    end

    // 3b. Depositing sibling slice while another slice is forced preserves pre-force driven value.
    if (uvm_hdl_force("top.mem[0]", 32'hFACE_0000) &&
        uvm_hdl_read("top.mem[0]", rval) && rval[31:0] == 32'hFACE_0000 &&
        uvm_hdl_deposit("top.mem[1]", 32'hBEEF_1111) &&
        uvm_hdl_read("top.mem[0]", rval) && rval[31:0] == 32'hFACE_0000 &&
        uvm_hdl_read("top.mem[1]", rval) && rval[31:0] == 32'hBEEF_1111 &&
        uvm_hdl_release_and_read("top.mem[0]", rval) &&
        rval[31:0] == 32'h1111_0000 && mem[0] == 32'h1111_0000 &&
        mem[1] == 32'hBEEF_1111 && mem[2] == 32'h3333_CD03 && mem[3] == 32'h4444_0003) begin
      ok_force_deposit_sib = 1;
    end

    // 4. Slice force/release on 2D wire keeps siblings live and restores driver on release.
    if (uvm_hdl_force("top.wmem[2]", 32'hCAFE_BABE) &&
        uvm_hdl_read("top.wmem[2]", rval) && rval[31:0] == 32'hCAFE_BABE) begin
      src_wmem[0] = 32'h9999_8888;
      #1;
      if (wmem[0] == 32'h9999_8888 && wmem[2] == 32'hCAFE_BABE &&
          wmem[3] == 32'h0404_0404 &&
          uvm_hdl_release_and_read("top.wmem[2]", rval) &&
          rval[31:0] == 32'h0303_0303 && wmem[2] == 32'h0303_0303 &&
          uvm_hdl_force("top.wmem[1][15:8]", 8'h5A) &&
          wmem[1] == 32'h0202_5A02 &&
          uvm_hdl_release("top.wmem[1][15:8]") &&
          wmem[1] == 32'h0202_AA02) begin
        ok_force_2d = 1;
      end
    end

    // 5. 3D packed vector: check_path, read, bit/slice deposit, and sibling preservation.
    if (uvm_hdl_check_path("top.p[1]") == 1 &&
        uvm_hdl_check_path("top.p[1][2]") == 1 &&
        uvm_hdl_check_path("top.p[1][2][3:0]") == 1 &&
        uvm_hdl_check_path("top.p[2]") == 0 &&
        uvm_hdl_check_path("top.p[1][4]") == 0 &&
        uvm_hdl_check_path("top.p[1][2][8]") == 0 &&
        uvm_hdl_check_path("top.p[1][2][0][0]") == 0 &&
        uvm_hdl_read("top.p[1]", rval) && rval[31:0] == 32'hA1B2_C3D4 &&
        uvm_hdl_read("top.p[1][2]", rval) && rval[7:0] == 8'hB2 &&
        uvm_hdl_read("top.p[1][2][3:0]", rval) && rval[3:0] == 4'h2 &&
        uvm_hdl_read("top.p[1][2][7:4]", rval) && rval[3:0] == 4'hB &&
        uvm_hdl_read("top.p[1][2][5]", rval) && rval[0] == 1'b1 &&
        uvm_hdl_read("top.p[1][2][6]", rval) && rval[0] == 1'b0 &&
        uvm_hdl_deposit("top.p[1][2][3:0]", 4'h9) &&
        uvm_hdl_read("top.p[1][2]", rval) && rval[7:0] == 8'hB9 &&
        p[1] == 32'hA1B9_C3D4 && p[0] == 32'h0102_0304) begin
      ok_3d = 1;
    end
    $finish;
  end
endmodule
)sv";

  auto cr =
      svpp::frontend::CompileStringWithDiagnostics("uvm_hdl_multidim_2d3d.sv", std::string(kSrc));
  ASSERT_TRUE(cr.Ok() && cr.design.has_value()) << FormatDiags(cr);
  const auto& design = cr.design.value();

  // Standalone Kernel without VpiSession directly exercises uvm_runtime.cpp.
  svpp::sim::Kernel kernel(design);
  auto st = kernel.Run();
  ASSERT_TRUE(st.has_value()) << st.error().Format();
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_check_2d"), 1u);
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_read_2d"), 1u);
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_deposit_2d"), 1u);
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_force_deposit_sib"), 1u);
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_force_2d"), 1u);
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_3d"), 1u);
}

TEST(SvppUvm2020HdlBackdoorTest, UvmHdlMultiDimPackedAscendingNonZeroWideAndUnpackedArray) {
  constexpr const char* kSrc = R"sv(
module top;
  typedef logic [1023:0] uvm_hdl_data_t;
  import "DPI-C" context function int uvm_hdl_check_path(string path);
  import "DPI-C" context function int uvm_hdl_read(string path, output uvm_hdl_data_t value);
  import "DPI-C" context function int uvm_hdl_deposit(string path, uvm_hdl_data_t value);

  typedef struct packed {
    logic [7:0] hi;
    logic [7:0] lo;
  } pair16_t;

  logic [0:3][0:7]       asc;
  logic [5:2][11:4]      off_vec;
  logic [-2:-5][-1:-4]   neg_vec;
  pair16_t [1:0][1:0]    sp2d;
  logic [1:0][3:0][31:0] mat;
  logic [1:0][7:0]       uarr [0:3];

  int ok_asc = 0;
  int ok_nonzero = 0;
  int ok_neg = 0;
  int ok_struct2d = 0;
  int ok_wide = 0;
  int ok_uarr = 0;

  initial begin
    automatic uvm_hdl_data_t rval = '0;

    asc[0] = 8'hA5;
    asc[1] = 8'h3C;
    asc[2] = 8'h5A;
    asc[3] = 8'hF0;

    off_vec[2] = 8'h12;
    off_vec[3] = 8'h34;
    off_vec[4] = 8'h56;
    off_vec[5] = 8'h78;

    neg_vec[-5] = 4'h1;
    neg_vec[-4] = 4'h2;
    neg_vec[-3] = 4'hB;
    neg_vec[-2] = 4'hF;

    sp2d[0][0] = 16'h0001;
    sp2d[0][1] = 16'h0203;
    sp2d[1][0] = 16'h1011;
    sp2d[1][1] = 16'hABCD;

    mat[0] = 128'h0001_0002_0003_0004_0005_0006_0007_0008;
    mat[1] = 128'hA0A1_B0B1_C0C1_D0D1_E0E1_F0F1_1234_5678;

    uarr[0] = 16'h0102;
    uarr[1] = 16'h1112;
    uarr[2] = 16'hABCD;
    uarr[3] = 16'h3132;
    #1;

    // 1. Ascending packed ranges (`logic [0:3][0:7] asc;`).
    if (uvm_hdl_check_path("top.asc[0]") == 1 &&
        uvm_hdl_check_path("top.asc[0][0:3]") == 1 &&
        uvm_hdl_check_path("top.asc[0][0+:4]") == 1 &&
        uvm_hdl_check_path("top.asc[0][7-:4]") == 1 &&
        uvm_hdl_check_path("top.asc[0][3:0]") == 0 &&
        uvm_hdl_check_path("top.asc[2:1]") == 0 &&
        uvm_hdl_check_path("top.asc[4]") == 0 &&
        uvm_hdl_check_path("top.asc[-1]") == 0 &&
        uvm_hdl_check_path("top.asc[0][8]") == 0 &&
        uvm_hdl_check_path("top.asc[0][6+:4]") == 0 &&
        uvm_hdl_check_path("top.asc[0][1-:4]") == 0 &&
        uvm_hdl_read("top.asc[0]", rval) && rval[7:0] == 8'hA5 &&
        uvm_hdl_read("top.asc[3]", rval) && rval[7:0] == 8'hF0 &&
        uvm_hdl_read("top.asc[0][0]", rval) && rval[0] == asc[0][0] &&
        uvm_hdl_read("top.asc[0][1]", rval) && rval[0] == asc[0][1] &&
        uvm_hdl_read("top.asc[0][7]", rval) && rval[0] == asc[0][7] &&
        uvm_hdl_read("top.asc[0][0:3]", rval) && rval[3:0] == 4'hA &&
        uvm_hdl_read("top.asc[0][4:7]", rval) && rval[3:0] == 4'h5 &&
        uvm_hdl_read("top.asc[0][0+:4]", rval) && rval[3:0] == 4'hA &&
        uvm_hdl_read("top.asc[0][7-:4]", rval) && rval[3:0] == 4'h5 &&
        uvm_hdl_read("top.asc[1:2]", rval) && rval[15:0] == 16'h3C5A &&
        uvm_hdl_deposit("top.asc[0][0:3]", 4'h6) &&
        asc[0] == 8'h65 && asc[1] == 8'h3C && asc[2] == 8'h5A && asc[3] == 8'hF0 &&
        uvm_hdl_deposit("top.asc[2]", 8'h99) &&
        asc[0] == 8'h65 && asc[1] == 8'h3C && asc[2] == 8'h99 && asc[3] == 8'hF0) begin
      ok_asc = 1;
    end

    // 2. Non-zero LSB bounds (`logic [5:2][11:4] off_vec;`).
    if (uvm_hdl_check_path("top.off_vec[2]") == 1 &&
        uvm_hdl_check_path("top.off_vec[5][11:4]") == 1 &&
        uvm_hdl_check_path("top.off_vec[3][4:11]") == 0 &&
        uvm_hdl_check_path("top.off_vec[1]") == 0 &&
        uvm_hdl_check_path("top.off_vec[6]") == 0 &&
        uvm_hdl_check_path("top.off_vec[3][3]") == 0 &&
        uvm_hdl_check_path("top.off_vec[3][12]") == 0 &&
        uvm_hdl_read("top.off_vec[3]", rval) && rval[7:0] == 8'h34 &&
        uvm_hdl_read("top.off_vec[3][7:4]", rval) && rval[3:0] == 4'h4 &&
        uvm_hdl_read("top.off_vec[3][11:8]", rval) && rval[3:0] == 4'h3 &&
        uvm_hdl_deposit("top.off_vec[4][11:8]", 4'hE) &&
        off_vec[2] == 8'h12 && off_vec[3] == 8'h34 &&
        off_vec[4] == 8'hE6 && off_vec[5] == 8'h78) begin
      ok_nonzero = 1;
    end

    // 2b. Negative packed bounds (`logic [-2:-5][-1:-4] neg_vec;`).
    if (uvm_hdl_check_path("top.neg_vec[-3]") == 1 &&
        uvm_hdl_check_path("top.neg_vec[-3][-1:-2]") == 1 &&
        uvm_hdl_check_path("top.neg_vec[-3][-2:-1]") == 0 &&
        uvm_hdl_check_path("top.neg_vec[-1]") == 0 &&
        uvm_hdl_check_path("top.neg_vec[-6]") == 0 &&
        uvm_hdl_read("top.neg_vec[-3]", rval) && rval[3:0] == 4'hB &&
        uvm_hdl_read("top.neg_vec[-3][-1:-2]", rval) && rval[1:0] == 2'b10 &&
        uvm_hdl_read("top.neg_vec[-3][-4+:2]", rval) && rval[1:0] == 2'b11 &&
        uvm_hdl_read("top.neg_vec[-3][-1-:2]", rval) && rval[1:0] == 2'b10 &&
        uvm_hdl_deposit("top.neg_vec[-4][-1:-2]", 2'b11) &&
        neg_vec[-5] == 4'h1 && neg_vec[-4] == 4'hE &&
        neg_vec[-3] == 4'hB && neg_vec[-2] == 4'hF) begin
      ok_neg = 1;
    end

    // 2c. 2D packed array of 16-bit packed structs (`pair16_t [1:0][1:0] sp2d;`).
    if (uvm_hdl_check_path("top.sp2d[1][1][15:8]") == 1 &&
        uvm_hdl_check_path("top.sp2d[1][1][16]") == 0 &&
        uvm_hdl_check_path("top.sp2d[1][1][0][0]") == 0 &&
        uvm_hdl_read("top.sp2d[1]", rval) && rval[31:0] == 32'hABCD_1011 &&
        uvm_hdl_read("top.sp2d[1][1]", rval) && rval[15:0] == 16'hABCD &&
        uvm_hdl_read("top.sp2d[1][1][15:8]", rval) && rval[7:0] == 8'hAB &&
        uvm_hdl_deposit("top.sp2d[1][1][7:0]", 8'h5E) &&
        sp2d[1][1] == 16'hAB5E && sp2d[1][0] == 16'h1011 &&
        sp2d[0][1] == 16'h0203 && sp2d[0][0] == 16'h0001) begin
      ok_struct2d = 1;
    end

    // 3. Wide (> 64-bit) 128-bit row slice read and deposit (`logic [1:0][3:0][31:0] mat;`).
    if (uvm_hdl_read("top.mat[1]", rval) &&
        rval[127:0] == 128'hA0A1_B0B1_C0C1_D0D1_E0E1_F0F1_1234_5678 &&
        uvm_hdl_deposit("top.mat[1]", 128'h1122_3344_5566_7788_99AA_BBCC_DDEE_FF00) &&
        mat[1] == 128'h1122_3344_5566_7788_99AA_BBCC_DDEE_FF00 &&
        mat[0] == 128'h0001_0002_0003_0004_0005_0006_0007_0008 &&
        uvm_hdl_read("top.mat[1][2]", rval) && rval[31:0] == 32'h5566_7788) begin
      ok_wide = 1;
    end

    // 4. Unpacked array of multi-dim packed vectors (`logic [1:0][7:0] uarr [0:3];`).
    if (uvm_hdl_check_path("top.uarr[2]") == 1 &&
        uvm_hdl_check_path("top.uarr[4]") == 0 &&
        uvm_hdl_check_path("top.uarr[2][1]") == 0 &&
        uvm_hdl_read("top.uarr[2]", rval) && rval[15:0] == 16'hABCD &&
        uvm_hdl_deposit("top.uarr[2]", 16'h55AA) &&
        uarr[0] == 16'h0102 && uarr[1] == 16'h1112 &&
        uarr[2] == 16'h55AA && uarr[3] == 16'h3132) begin
      ok_uarr = 1;
    end
    $finish;
  end
endmodule
)sv";

  auto cr = svpp::frontend::CompileStringWithDiagnostics("uvm_hdl_multidim_asc_wide.sv",
                                                         std::string(kSrc));
  ASSERT_TRUE(cr.Ok() && cr.design.has_value()) << FormatDiags(cr);
  const auto& design = cr.design.value();

  // Standalone Kernel without VpiSession directly exercises uvm_runtime.cpp.
  svpp::sim::Kernel kernel(design);
  auto st = kernel.Run();
  ASSERT_TRUE(st.has_value()) << st.error().Format();
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_asc"), 1u);
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_nonzero"), 1u);
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_neg"), 1u);
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_struct2d"), 1u);
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_wide"), 1u);
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_uarr"), 1u);
}

TEST(SvppUvm2020HdlBackdoorTest, Wide2048BitUvmHdlBackdoorDepositReadForceRelease) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ps
package uvm_pkg;
  parameter int UVM_HDL_MAX_WIDTH = 2048;
  typedef logic [UVM_HDL_MAX_WIDTH-1:0] uvm_hdl_data_t;
endpackage

module wide_dut;
  logic [2047:0] wide_reg = '0;
  logic [2047:0] wide_drv = '0;
  logic [2079:0] too_wide_reg = '0;
  wire  [2047:0] wide_wire;
  assign wide_wire = wide_drv;
  initial begin
    wide_drv[31:0]      = 32'h1111_2222;
    wide_drv[1055:1024] = 32'h3333_4444;
    wide_drv[2047:2016] = 32'h5555_6666;
    #50;
    $finish;
  end
endmodule

module top;
  import uvm_pkg::*;
  import "DPI-C" function int uvm_hdl_deposit(string path, input uvm_hdl_data_t value);
  import "DPI-C" function int uvm_hdl_force(string path, input uvm_hdl_data_t value);
  import "DPI-C" function int uvm_hdl_release(string path);
  import "DPI-C" function int uvm_hdl_release_and_read(string path, output uvm_hdl_data_t value);
  import "DPI-C" function int uvm_hdl_read(string path, output uvm_hdl_data_t value);

  wide_dut u_dut();
  int ok_sv_deposit = 0;
  int ok_sv_force = 0;
  int ok_sv_release = 0;

  initial begin
    automatic uvm_hdl_data_t wval = '0;
    automatic uvm_hdl_data_t rval = '0;
    #2;
    wval[31:0]      = 32'hDEAD_BEEF;
    wval[1055:1024] = 32'hCAFE_BABE;
    wval[2047:2016] = 32'hA5A5_5A5A;
    if (uvm_hdl_deposit("top.u_dut.wide_reg", wval) &&
        uvm_hdl_read("top.u_dut.wide_reg", rval) &&
        rval[31:0] == 32'hDEAD_BEEF &&
        rval[1055:1024] == 32'hCAFE_BABE &&
        rval[2047:2016] == 32'hA5A5_5A5A) begin
      ok_sv_deposit = 1;
    end

    wval[31:0]      = 32'h0123_4567;
    wval[1055:1024] = 32'h89AB_CDEF;
    wval[2047:2016] = 32'hFEDC_BA98;
    if (uvm_hdl_force("top.u_dut.wide_wire", wval) &&
        uvm_hdl_read("top.u_dut.wide_wire", rval) &&
        rval[31:0] == 32'h0123_4567 &&
        rval[1055:1024] == 32'h89AB_CDEF &&
        rval[2047:2016] == 32'hFEDC_BA98) begin
      ok_sv_force = 1;
    end

    if (uvm_hdl_release_and_read("top.u_dut.wide_wire", rval) &&
        rval[31:0] == 32'h1111_2222 &&
        rval[1055:1024] == 32'h3333_4444 &&
        rval[2047:2016] == 32'h5555_6666) begin
      ok_sv_release = 1;
    end
  end
endmodule
)sv";

  auto cr = svpp::frontend::CompileStringWithDiagnostics("uvm_hdl_2048b.sv", std::string(kSv));
  ASSERT_TRUE(cr.Ok() && cr.design.has_value()) << FormatDiags(cr);
  const auto& design = cr.design.value();

  // 1. VPI-backed UVM HDL bridge (both SV DPI calls and direct C ABI on 2048-bit vectors).
  svpp::sim::RunOptions cfg;
  cfg.max_time = 20000;
  svpp::sim::Kernel kernel(design, cfg);
  svpp::vpi::VpiSession vpi(design, kernel);

  auto st = kernel.Run();
  ASSERT_TRUE(st.has_value()) << st.error().Format();
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_sv_deposit"), 1u);
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_sv_force"), 1u);
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_sv_release"), 1u);

  // Direct C ABI exercise with 64-word (2048-bit) s_vpi_vecval_vpi buffers.
  constexpr size_t kWords = 64u;
  std::vector<s_vpi_vecval_vpi> wbuf(kWords, s_vpi_vecval_vpi{.aval = 0u, .bval = 0u});
  std::vector<s_vpi_vecval_vpi> rbuf(kWords, s_vpi_vecval_vpi{.aval = 0u, .bval = 0u});
  wbuf[0].aval = 0x13572468u;
  wbuf[32].aval = 0x9BDF8ACEu;  // bits [1055:1024] (> 1024-bit boundary)
  wbuf[63].aval = 0xFACEB00Cu;  // bits [2047:2016]

  // Signals wider than UVM_HDL_MAX_WIDTH (2048) must still be rejected cleanly.
  EXPECT_EQ(uvm_hdl_deposit("top.u_dut.too_wide_reg", wbuf.data()), 0);

  EXPECT_EQ(uvm_hdl_deposit("top.u_dut.wide_reg", wbuf.data()), 1);
  EXPECT_EQ(uvm_hdl_read("top.u_dut.wide_reg", rbuf.data()), 1);
  EXPECT_EQ(rbuf[0].aval, 0x13572468u);
  EXPECT_EQ(rbuf[32].aval, 0x9BDF8ACEu);
  EXPECT_EQ(rbuf[63].aval, 0xFACEB00Cu);
  EXPECT_EQ(rbuf[63].bval, 0u);

  wbuf[0].aval = 0xAAAA1111u;
  wbuf[32].aval = 0xBBBB2222u;
  wbuf[63].aval = 0xCCCC3333u;
  EXPECT_EQ(uvm_hdl_force("top.u_dut.wide_wire", wbuf.data()), 1);
  std::fill(rbuf.begin(), rbuf.end(), s_vpi_vecval_vpi{.aval = 0u, .bval = 0u});
  EXPECT_EQ(uvm_hdl_read("top.u_dut.wide_wire", rbuf.data()), 1);
  EXPECT_EQ(rbuf[0].aval, 0xAAAA1111u);
  EXPECT_EQ(rbuf[32].aval, 0xBBBB2222u);
  EXPECT_EQ(rbuf[63].aval, 0xCCCC3333u);

  EXPECT_EQ(uvm_hdl_release("top.u_dut.wide_wire"), 1);
  std::fill(rbuf.begin(), rbuf.end(), s_vpi_vecval_vpi{.aval = 0u, .bval = 0u});
  EXPECT_EQ(uvm_hdl_read("top.u_dut.wide_wire", rbuf.data()), 1);
  EXPECT_EQ(rbuf[0].aval, 0x11112222u);
  EXPECT_EQ(rbuf[32].aval, 0x33334444u);
  EXPECT_EQ(rbuf[63].aval, 0x55556666u);
}

}  // namespace
