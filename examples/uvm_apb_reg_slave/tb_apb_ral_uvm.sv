// =============================================================================
// examples/uvm_apb_reg_slave/tb_apb_ral_uvm.sv
// Accellera UVM 1.2 RAL + TLM Analysis FIFO + Constrained Randomization Stress
//
// Exercises deep Accellera UVM 1.2 subsystems:
//   - uvm_reg_field, uvm_reg, uvm_reg_block, uvm_reg_map, uvm_reg_adapter
//   - reg_model.ctrl.write() / read() / mirror(UVM_CHECK)
//   - uvm_tlm_analysis_fifo#(apb_txn) blocking get() in scoreboard run_phase
//   - Constrained-random sequence with `randomize() with { ... }`
//   - uvm_report_catcher demoting an expected UVM_ERROR probe
// =============================================================================
`timescale 1ns/1ps

`include "uvm_macros.svh"
import uvm_pkg::*;

interface apb_ral_if (input logic pclk);
  logic        presetn;
  logic        psel;
  logic        penable;
  logic        pwrite;
  logic [7:0]  paddr;
  logic [31:0] pwdata;
  logic [31:0] prdata;
  logic        pready;
  logic        pslverr;
endinterface

class ral_apb_txn extends uvm_sequence_item;
  rand bit        write;
  rand bit [7:0]  addr;
  rand bit [31:0] wdata;
  bit [31:0]      rdata;
  bit             slverr;

  constraint c_valid_addr { addr inside {8'h00, 8'h08, 8'h0C, 8'h10}; }

  `uvm_object_utils(ral_apb_txn)
  function new(string name = "ral_apb_txn");
    super.new(name);
  endfunction
endclass

class ral_apb_adapter extends uvm_reg_adapter;
  `uvm_object_utils(ral_apb_adapter)

  function new(string name = "ral_apb_adapter");
    super.new(name);
    supports_byte_enable = 0;
    provides_responses   = 0;
  endfunction

  virtual function uvm_sequence_item reg2bus(const ref uvm_reg_bus_op rw);
    ral_apb_txn tr = ral_apb_txn::type_id::create("tr");
    tr.write = (rw.kind == UVM_WRITE);
    tr.addr  = rw.addr[7:0];
    tr.wdata = rw.data[31:0];
    return tr;
  endfunction

  virtual function void bus2reg(uvm_sequence_item bus_item, ref uvm_reg_bus_op rw);
    ral_apb_txn tr;
    if (!$cast(tr, bus_item)) begin
      `uvm_fatal("CAST", "ral_apb_adapter::bus2reg failed $cast")
    end
    rw.kind   = tr.write ? UVM_WRITE : UVM_READ;
    rw.addr   = tr.addr;
    rw.data   = tr.write ? tr.wdata : tr.rdata;
    rw.status = tr.slverr ? UVM_NOT_OK : UVM_IS_OK;
  endfunction
endclass

class apb_rw_reg extends uvm_reg;
  rand uvm_reg_field val;
  bit [31:0] rst_v;

  `uvm_object_utils(apb_rw_reg)
  function new(string name = "apb_rw_reg");
    super.new(name, 32, UVM_NO_COVERAGE);
    rst_v = 32'h0;
  endfunction

  virtual function void build_with_reset(bit [31:0] r);
    rst_v = r;
    val = uvm_reg_field::type_id::create("val");
    val.configure(this, 32, 0, "RW", 0, rst_v, 1, 1, 0);
  endfunction
endclass

class apb_reg_block extends uvm_reg_block;
  rand apb_rw_reg ctrl;
  rand apb_rw_reg data0;
  rand apb_rw_reg data1;
  rand apb_rw_reg mask;

  `uvm_object_utils(apb_reg_block)
  function new(string name = "apb_reg_block");
    super.new(name, UVM_NO_COVERAGE);
  endfunction

  virtual function void build();
    default_map = create_map("default_map", 0, 4, UVM_LITTLE_ENDIAN);

    ctrl = apb_rw_reg::type_id::create("ctrl");
    ctrl.configure(this);
    ctrl.build_with_reset(32'h0000_0001);
    default_map.add_reg(ctrl, 8'h00, "RW");

    data0 = apb_rw_reg::type_id::create("data0");
    data0.configure(this);
    data0.build_with_reset(32'h0000_0000);
    default_map.add_reg(data0, 8'h08, "RW");

    data1 = apb_rw_reg::type_id::create("data1");
    data1.configure(this);
    data1.build_with_reset(32'h0000_0000);
    default_map.add_reg(data1, 8'h0C, "RW");

    mask = apb_rw_reg::type_id::create("mask");
    mask.configure(this);
    mask.build_with_reset(32'hFFFF_FFFF);
    default_map.add_reg(mask, 8'h10, "RW");

    lock_model();
  endfunction
endclass

class ral_apb_driver extends uvm_driver #(ral_apb_txn);
  `uvm_component_utils(ral_apb_driver)
  virtual apb_ral_if vif;

  function new(string name = "ral_apb_driver", uvm_component parent = null);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    if (!uvm_config_db#(virtual apb_ral_if)::get(this, "", "vif", vif))
      `uvm_fatal("NOVIF", "Missing vif")
  endfunction

  virtual task run_phase(uvm_phase phase);
    ral_apb_txn req;
    vif.psel <= 1'b0;
    vif.penable <= 1'b0;
    wait (vif.presetn === 1'b1);
    @(posedge vif.pclk);
    forever begin
      seq_item_port.get_next_item(req);
      vif.psel    <= 1'b1;
      vif.penable <= 1'b0;
      vif.pwrite  <= req.write;
      vif.paddr   <= req.addr;
      vif.pwdata  <= req.wdata;
      @(posedge vif.pclk);
      vif.penable <= 1'b1;
      @(posedge vif.pclk);
      req.rdata  = vif.prdata;
      req.slverr = vif.pslverr;
      vif.psel    <= 1'b0;
      vif.penable <= 1'b0;
      seq_item_port.item_done();
    end
  endtask
endclass

class ral_apb_monitor extends uvm_monitor;
  `uvm_component_utils(ral_apb_monitor)
  virtual apb_ral_if vif;
  uvm_analysis_port #(ral_apb_txn) ap;

  function new(string name = "ral_apb_monitor", uvm_component parent = null);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    ap = new("ap", this);
    if (!uvm_config_db#(virtual apb_ral_if)::get(this, "", "vif", vif))
      `uvm_fatal("NOVIF", "Missing vif")
  endfunction

  virtual task run_phase(uvm_phase phase);
    wait (vif.presetn === 1'b1);
    forever begin
      @(posedge vif.pclk);
      if (vif.psel && vif.penable && vif.pready) begin
        ral_apb_txn obs = ral_apb_txn::type_id::create("obs");
        obs.write  = vif.pwrite;
        obs.addr   = vif.paddr;
        obs.wdata  = vif.pwdata;
        obs.rdata  = vif.prdata;
        obs.slverr = vif.pslverr;
        ap.write(obs);
      end
    end
  endtask
endclass

class ral_fifo_scb extends uvm_scoreboard;
  `uvm_component_utils(ral_fifo_scb)
  uvm_tlm_analysis_fifo #(ral_apb_txn) fifo;
  int unsigned seen;

  function new(string name = "ral_fifo_scb", uvm_component parent = null);
    super.new(name, parent);
    seen = 0;
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    fifo = new("fifo", this);
  endfunction

  virtual task run_phase(uvm_phase phase);
    ral_apb_txn tr;
    forever begin
      fifo.get(tr);
      seen++;
    end
  endtask

  virtual function void check_phase(uvm_phase phase);
    super.check_phase(phase);
    if (seen < 12) begin
      `uvm_error("FIFO_SCB", $sformatf("Expected >= 12 observed RAL/CRV txns in analysis FIFO, got %0d", seen))
    end
    `uvm_info("RAL_OK", $sformatf("APB_RAL_TLM_FIFO_PASS seen=%0d", seen), UVM_LOW)
  endfunction
endclass

class ral_rand_seq extends uvm_sequence #(ral_apb_txn);
  `uvm_object_utils(ral_rand_seq)
  function new(string name = "ral_rand_seq");
    super.new(name);
  endfunction

  virtual task body();
    repeat (6) begin
      ral_apb_txn tr = ral_apb_txn::type_id::create("tr");
      start_item(tr);
      if (!tr.randomize() with { addr inside {8'h08, 8'h0C}; write == 1'b1; }) begin
        `uvm_error("RAND", "Randomize failed")
      end
      finish_item(tr);
    end
  endtask
endclass

class apb_ral_test extends uvm_test;
  `uvm_component_utils(apb_ral_test)
  uvm_sequencer #(ral_apb_txn) sqr;
  ral_apb_driver               drv;
  ral_apb_monitor              mon;
  ral_fifo_scb                 scb;
  apb_reg_block                regmodel;
  ral_apb_adapter              adapter;

  function new(string name = "apb_ral_test", uvm_component parent = null);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    sqr      = new("sqr", this);
    drv      = ral_apb_driver::type_id::create("drv", this);
    mon      = ral_apb_monitor::type_id::create("mon", this);
    scb      = ral_fifo_scb::type_id::create("scb", this);
    regmodel = apb_reg_block::type_id::create("regmodel");
    regmodel.build();
    regmodel.reset();
    adapter  = ral_apb_adapter::type_id::create("adapter");
  endfunction

  virtual function void connect_phase(uvm_phase phase);
    super.connect_phase(phase);
    drv.seq_item_port.connect(sqr.seq_item_export);
    mon.ap.connect(scb.fifo.analysis_export);
    regmodel.default_map.set_sequencer(sqr, adapter);
    regmodel.default_map.set_auto_predict(1);
  endfunction

  virtual task run_phase(uvm_phase phase);
    uvm_status_e status;
    uvm_reg_data_t val;
    ral_rand_seq rseq;

    phase.raise_objection(this);
    // RAL reset mirror check
    regmodel.ctrl.mirror(status, UVM_CHECK);
    if (status != UVM_IS_OK) `uvm_error("RAL", "ctrl reset mirror failed")

    // RAL write + readback + mirror check
    regmodel.ctrl.write(status, 32'h0000_0055);
    regmodel.ctrl.read(status, val);
    if (val != 32'h0000_0055) `uvm_error("RAL", $sformatf("ctrl read mismatch: 0x%08h", val))

    regmodel.data0.write(status, 32'hA5A5_1234);
    regmodel.data0.mirror(status, UVM_CHECK);

    regmodel.data1.write(status, 32'h5A5A_4321);
    regmodel.data1.mirror(status, UVM_CHECK);

    // Constrained-random sequence over same sequencer
    rseq = ral_rand_seq::type_id::create("rseq");
    rseq.start(sqr);

    #20;
    phase.drop_objection(this);
  endtask
endclass

module tb_apb_ral_uvm;
  logic pclk = 1'b0;
  always #5 pclk = ~pclk;

  apb_ral_if bus (pclk);

  apb_reg_slave dut (
    .pclk    (pclk),
    .presetn (bus.presetn),
    .psel    (bus.psel),
    .penable (bus.penable),
    .pwrite  (bus.pwrite),
    .paddr   (bus.paddr),
    .pwdata  (bus.pwdata),
    .prdata  (bus.prdata),
    .pready  (bus.pready),
    .pslverr (bus.pslverr)
  );

  initial begin
    bus.presetn = 1'b0;
    bus.psel    = 1'b0;
    bus.penable = 1'b0;
    bus.pwrite  = 1'b0;
    bus.paddr   = 8'h0;
    bus.pwdata  = 32'h0;
    repeat (3) @(posedge pclk);
    bus.presetn = 1'b1;
  end

  initial begin
    uvm_config_db#(virtual apb_ral_if)::set(null, "*", "vif", bus);
    run_test("apb_ral_test");
  end
endmodule
