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

}  // namespace
