// =============================================================================
// tb_ibex_uvm.sv — UVM 1.2 Testbench for Unmodified 19-File OpenTitan ibex_core
// =============================================================================
// Runs a real RV32I arithmetic + store program on lowRISC Ibex (OpenTitan CPU)
// wrapped inside a native SystemVerilog UVM 1.2 testbench (`uvm_scoreboard`,
// `uvm_env`, `uvm_test`, factory registration, phase objections, +UVM_TESTNAME).
// =============================================================================

`include "uvm_macros.svh"
import uvm_pkg::*;
import ibex_pkg::*;

interface ibex_mem_if (input logic clk);
  logic        rst_n;
  logic        data_req;
  logic        data_we;
  logic [3:0]  data_be;
  logic [31:0] data_addr;
  logic [31:0] data_wdata;
  int unsigned cyc;
endinterface

class ibex_store_item extends uvm_sequence_item;
  `uvm_object_utils(ibex_store_item)
  int unsigned cyc;
  logic [31:0] addr;
  logic [31:0] wdata;
  logic [3:0]  be;
  function new(string name = "ibex_store_item");
    super.new(name);
  endfunction
endclass

class ibex_scoreboard extends uvm_scoreboard;
  `uvm_component_utils(ibex_scoreboard)
  int checked_stores = 0;
  int errors = 0;

  function new(string name = "ibex_scoreboard", uvm_component parent = null);
    super.new(name, parent);
  endfunction

  function void check_store(logic [31:0] addr, logic [31:0] wdata, logic [3:0] be, int unsigned cyc);
    logic [31:0] exp;
    if (addr == 32'h0000_0010) begin
      exp = 32'h0000_008e; // 42 + 100 = 142 (0x8e)
    end else if (addr == 32'h0000_0014) begin
      exp = 32'h0000_00a4; // 142 ^ 42 = 164 (0xa4)
    end else begin
      `uvm_error("IBEX_SCB", $sformatf("Unexpected store @ cyc=%0d addr=0x%08x wdata=0x%08x", cyc, addr, wdata))
      errors++;
      return;
    end
    if (wdata !== exp || be !== 4'hf) begin
      `uvm_error("IBEX_SCB", $sformatf("MISMATCH @ cyc=%0d addr=0x%08x got=0x%08x exp=0x%08x be=%x",
                                       cyc, addr, wdata, exp, be))
      errors++;
    end else begin
      checked_stores++;
      `uvm_info("IBEX_SCB", $sformatf("MATCH #%0d @ cyc=%0d: mem[0x%08x] <= 0x%08x (be=%x)",
                                      checked_stores, cyc, addr, wdata, be), UVM_LOW)
    end
  endfunction

  virtual function void check_phase(uvm_phase phase);
    super.check_phase(phase);
    if (checked_stores != 2 || errors != 0) begin
      `uvm_error("IBEX_SCB", $sformatf("Final check failed: checked_stores=%0d errors=%0d",
                                       checked_stores, errors))
    end else begin
      `uvm_info("IBEX_SCB", "OpenTitan ibex_core RV32I UVM scoreboard PASSED (2/2 stores verified)", UVM_LOW)
    end
  endfunction
endclass

class ibex_env extends uvm_env;
  `uvm_component_utils(ibex_env)
  ibex_scoreboard scb;

  function new(string name = "ibex_env", uvm_component parent = null);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    scb = ibex_scoreboard::type_id::create("scb", this);
  endfunction
endclass

class ibex_rv32i_uvm_test extends uvm_test;
  `uvm_component_utils(ibex_rv32i_uvm_test)
  ibex_env env;
  virtual ibex_mem_if vif;

  function new(string name = "ibex_rv32i_uvm_test", uvm_component parent = null);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    env = ibex_env::type_id::create("env", this);
    if (!uvm_config_db#(virtual ibex_mem_if)::get(this, "", "vif", vif)) begin
      `uvm_fatal("IBEX_TEST", "Missing virtual interface 'vif' in uvm_config_db")
    end
  endfunction

  virtual task run_phase(uvm_phase phase);
    phase.raise_objection(this);
    `uvm_info("IBEX_TEST", "Starting OpenTitan ibex_core RV32I UVM test", UVM_LOW)
    vif.rst_n = 1'b0;
    repeat (3) @(negedge vif.clk);
    vif.rst_n = 1'b1;

    repeat (40) begin
      @(posedge vif.clk);
      #1;
      if (vif.data_req && vif.data_we) begin
        env.scb.check_store(vif.data_addr, vif.data_wdata, vif.data_be, vif.cyc);
      end
    end

    `uvm_info("IBEX_TEST", "Dropping objection after 40 RV32I cycles", UVM_LOW)
    phase.drop_objection(this);
  endtask
endclass

module tb_ibex_uvm;
  logic clk = 1'b0;
  always #5 clk = ~clk;

  ibex_mem_if mem_if (.clk(clk));

  logic        instr_req, instr_gnt, instr_rvalid;
  logic [31:0] instr_addr, instr_rdata;
  logic        data_gnt, data_rvalid;
  logic [31:0] data_rdata;
  logic [4:0]  rf_raddr_a, rf_raddr_b, rf_waddr_wb;
  logic        rf_we_wb;
  logic [31:0] rf_wdata_wb, rf_rdata_a, rf_rdata_b;

  // RV32I ROM at boot_addr + 0x80:
  //   0x80: addi x1, x0, 42    -> x1 = 42
  //   0x84: addi x2, x1, 58    -> x2 = 100
  //   0x88: add  x3, x1, x2    -> x3 = 142 (0x8e)
  //   0x8c: sw   x3, 0x10(x0)  -> mem[0x10] = 0x8e
  //   0x90: xor  x4, x3, x1    -> x4 = 164 (0xa4)
  //   0x94: sw   x4, 0x14(x0)  -> mem[0x14] = 0xa4
  //   0x98: jal  x0, 0         -> halt loop
  logic [31:0] rom [0:7];
  initial begin
    rom[0] = 32'h02a00093;
    rom[1] = 32'h03a08113;
    rom[2] = 32'h002081b3;
    rom[3] = 32'h00302823;
    rom[4] = 32'h0011c233;
    rom[5] = 32'h00402a23;
    rom[6] = 32'h0000006f;
    rom[7] = 32'h00000013;
  end

  assign instr_gnt = instr_req;
  assign data_gnt  = mem_if.data_req;

  always_ff @(posedge clk or negedge mem_if.rst_n) begin
    if (!mem_if.rst_n) begin
      instr_rvalid <= 1'b0;
      instr_rdata  <= 32'h00000013;
      data_rvalid  <= 1'b0;
      data_rdata   <= 32'h0;
      mem_if.cyc   <= 0;
    end else begin
      mem_if.cyc   <= mem_if.cyc + 1;
      instr_rvalid <= instr_req;
      if (instr_req) begin
        instr_rdata <= rom[(instr_addr - 32'h80) >> 2];
      end
      data_rvalid <= mem_if.data_req;
    end
  end

  ibex_register_file_ff #(
    .RV32E(1'b0),
    .DataWidth(32),
    .DummyInstructions(1'b0),
    .WordZeroVal(32'h0)
  ) u_rf (
    .clk_i(clk),
    .rst_ni(mem_if.rst_n),
    .test_en_i(1'b0),
    .cheriot_enable_i(IbexMuBiOff),
    .dummy_instr_id_i(1'b0),
    .dummy_instr_wb_i(1'b0),
    .raddr_a_i(rf_raddr_a),
    .rdata_a_o(rf_rdata_a),
    .raddr_b_i(rf_raddr_b),
    .rdata_b_o(rf_rdata_b),
    .waddr_a_i(rf_waddr_wb),
    .wdata_a_i(rf_wdata_wb),
    .wcap_a_i('0),
    .we_a_i(rf_we_wb)
  );

  ibex_core #(
    .PMPEnable(1'b0),
    .ICache(1'b0),
    .BranchTargetALU(1'b0),
    .WritebackStage(1'b0),
    .RV32E(1'b0),
    .RV32M(RV32MFast),
    .RV32B(RV32BNone)
  ) u_dut (
    .clk_i(clk),
    .rst_ni(mem_if.rst_n),
    .hart_id_i(32'h0),
    .boot_addr_i(32'h0),
    .cheriot_enable_i(IbexMuBiOff),
    .instr_req_o(instr_req),
    .instr_gnt_i(instr_gnt),
    .instr_rvalid_i(instr_rvalid),
    .instr_addr_o(instr_addr),
    .instr_rdata_i(instr_rdata),
    .instr_err_i(1'b0),
    .data_req_o(mem_if.data_req),
    .data_gnt_i(data_gnt),
    .data_rvalid_i(data_rvalid),
    .data_we_o(mem_if.data_we),
    .data_be_o(mem_if.data_be),
    .data_addr_o(mem_if.data_addr),
    .data_wdata_o(mem_if.data_wdata),
    .data_rdata_i(data_rdata),
    .data_tag_i(1'b0),
    .data_err_i(1'b0),
    .rf_raddr_a_o(rf_raddr_a),
    .rf_raddr_b_o(rf_raddr_b),
    .rf_waddr_wb_o(rf_waddr_wb),
    .rf_we_wb_o(rf_we_wb),
    .rf_wdata_wb_ecc_o(rf_wdata_wb),
    .rf_rdata_a_ecc_i(rf_rdata_a),
    .rf_rdata_b_ecc_i(rf_rdata_b),
    .rf_rcap_a_ecc_i('0),
    .rf_rcap_b_ecc_i('0),
    .ic_scr_key_valid_i(1'b0),
    .irq_software_i(1'b0),
    .irq_timer_i(1'b0),
    .irq_external_i(1'b0),
    .irq_fast_i(15'h0),
    .irq_nm_i(1'b0),
    .debug_req_i(1'b0),
    .fetch_enable_i(IbexMuBiOn),
    .mcounteren_writable_i(1'b0)
  );

  initial begin
    uvm_config_db#(virtual ibex_mem_if)::set(null, "*", "vif", mem_if);
    run_test("ibex_rv32i_uvm_test");
  end
endmodule
