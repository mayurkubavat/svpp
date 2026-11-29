// =============================================================================
// examples/uvm_apb_reg_slave/tb_apb_uvm.sv
// Full Accellera UVM 1.2 APB3 Verification Environment (Golden Example)
//
// Exercises:
//   - uvm_sequence_item + factory registration + set_type_override_by_type
//   - uvm_sequence / uvm_sequencer / uvm_driver handshake (start_item / finish_item)
//   - uvm_monitor + uvm_analysis_port -> uvm_scoreboard (uvm_analysis_imp)
//   - uvm_config_db#(virtual apb_if)
//   - Golden register model checking RW, RO, MASK, W1C, and PSLVERR
//   - uvm_phase raise_objection / drop_objection
// =============================================================================
`timescale 1ns/1ps

`include "uvm_macros.svh"
import uvm_pkg::*;

interface apb_if (input logic pclk);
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

class apb_txn extends uvm_sequence_item;
  rand bit        write;
  rand bit [7:0]  addr;
  rand bit [31:0] wdata;
  bit [31:0]      rdata;
  bit             slverr;

  `uvm_object_utils(apb_txn)

  function new(string name = "apb_txn");
    super.new(name);
  endfunction

  virtual function string tag();
    return "BASE";
  endfunction

  virtual function string convert2string();
    return $sformatf("[%s] %s addr=0x%02h wdata=0x%08h rdata=0x%08h err=%0b",
                     tag(), write ? "WR" : "RD", addr, wdata, rdata, slverr);
  endfunction
endclass

class apb_txn_ext extends apb_txn;
  `uvm_object_utils(apb_txn_ext)

  function new(string name = "apb_txn_ext");
    super.new(name);
  endfunction

  virtual function string tag();
    return "OVERRIDE";
  endfunction
endclass

class apb_sequencer extends uvm_sequencer #(apb_txn);
  `uvm_component_utils(apb_sequencer)
  function new(string name = "apb_sequencer", uvm_component parent = null);
    super.new(name, parent);
  endfunction
endclass

class apb_reg_seq extends uvm_sequence #(apb_txn);
  `uvm_object_utils(apb_reg_seq)

  int unsigned txns_sent;
  int unsigned override_seen;

  function new(string name = "apb_reg_seq");
    super.new(name);
    txns_sent = 0;
    override_seen = 0;
  endfunction

  task automatic do_op(bit wr, bit [7:0] addr, bit [31:0] data);
    apb_txn tr;
    tr = apb_txn::type_id::create("tr");
    if (tr.tag() == "OVERRIDE") override_seen++;
    start_item(tr);
    tr.write = wr;
    tr.addr  = addr;
    tr.wdata = data;
    finish_item(tr);
    txns_sent++;
  endtask

  virtual task body();
    // 1. Read reset defaults
    do_op(0, 8'h00, 32'h0);
    do_op(0, 8'h04, 32'h0);
    do_op(0, 8'h10, 32'h0);
    // 2. Write CTRL, read back STATUS
    do_op(1, 8'h00, 32'h0000_00A0);
    do_op(0, 8'h00, 32'h0);
    do_op(0, 8'h04, 32'h0);
    // 3. Attempt write to RO STATUS (must be ignored)
    do_op(1, 8'h04, 32'hFFFF_FFFF);
    do_op(0, 8'h04, 32'h0);
    // 4. Program MASK, write DATA0/DATA1, check masked readback + IRQ_STAT latch
    do_op(1, 8'h10, 32'h00FF_00FF);
    do_op(1, 8'h08, 32'h1234_567A);
    do_op(0, 8'h08, 32'h0);
    do_op(1, 8'h0C, 32'hCAFE_BABE);
    do_op(0, 8'h0C, 32'h0);
    do_op(0, 8'h14, 32'h0);
    // 5. W1C partial clear on IRQ_STAT (clear bit 1, leave bit 3)
    do_op(1, 8'h14, 32'h0000_0002);
    do_op(0, 8'h14, 32'h0);
    // 6. Invalid address -> expect PSLVERR
    do_op(0, 8'h7C, 32'h0);
    do_op(1, 8'hFC, 32'h1122_3344);
  endtask
endclass

class apb_driver extends uvm_driver #(apb_txn);
  `uvm_component_utils(apb_driver)
  virtual apb_if vif;

  function new(string name = "apb_driver", uvm_component parent = null);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    if (!uvm_config_db#(virtual apb_if)::get(this, "", "vif", vif)) begin
      `uvm_fatal("NOVIF", "apb_driver could not get vif from uvm_config_db")
    end
  endfunction

  virtual task run_phase(uvm_phase phase);
    apb_txn req;
    vif.psel    <= 1'b0;
    vif.penable <= 1'b0;
    vif.pwrite  <= 1'b0;
    vif.paddr   <= 8'h00;
    vif.pwdata  <= 32'h0;
    wait (vif.presetn === 1'b1);
    @(posedge vif.pclk);

    forever begin
      seq_item_port.get_next_item(req);
      // SETUP phase
      vif.psel    <= 1'b1;
      vif.penable <= 1'b0;
      vif.pwrite  <= req.write;
      vif.paddr   <= req.addr;
      vif.pwdata  <= req.wdata;
      @(posedge vif.pclk);
      // ACCESS phase
      vif.penable <= 1'b1;
      @(posedge vif.pclk);
      req.rdata  = vif.prdata;
      req.slverr = vif.pslverr;
      // IDLE
      vif.psel    <= 1'b0;
      vif.penable <= 1'b0;
      seq_item_port.item_done();
    end
  endtask
endclass

class apb_monitor extends uvm_monitor;
  `uvm_component_utils(apb_monitor)
  virtual apb_if vif;
  uvm_analysis_port #(apb_txn) ap;

  function new(string name = "apb_monitor", uvm_component parent = null);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    ap = new("ap", this);
    if (!uvm_config_db#(virtual apb_if)::get(this, "", "vif", vif)) begin
      `uvm_fatal("NOVIF", "apb_monitor could not get vif from uvm_config_db")
    end
  endfunction

  virtual task run_phase(uvm_phase phase);
    wait (vif.presetn === 1'b1);
    forever begin
      @(posedge vif.pclk);
      if (vif.psel && vif.penable && vif.pready) begin
        apb_txn obs = apb_txn::type_id::create("obs");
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

class apb_scoreboard extends uvm_scoreboard;
  `uvm_component_utils(apb_scoreboard)
  uvm_analysis_imp #(apb_txn, apb_scoreboard) imp;

  bit [31:0] m_ctrl;
  bit [31:0] m_data0;
  bit [31:0] m_data1;
  bit [31:0] m_mask;
  bit [3:0]  m_irq;
  int unsigned checked;
  int unsigned slverrs;

  function new(string name = "apb_scoreboard", uvm_component parent = null);
    super.new(name, parent);
    m_ctrl  = 32'h0000_0001;
    m_data0 = 32'h0;
    m_data1 = 32'h0;
    m_mask  = 32'hFFFF_FFFF;
    m_irq   = 4'h0;
    checked = 0;
    slverrs = 0;
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    imp = new("imp", this);
  endfunction

  virtual function void write(apb_txn tr);
    bit [31:0] exp_rdata = 32'h0;
    bit        exp_err   = 1'b0;
    case (tr.addr)
      8'h00: exp_rdata = m_ctrl;
      8'h04: exp_rdata = {24'h0, m_irq, 3'h0, m_ctrl[0]};
      8'h08: exp_rdata = m_data0;
      8'h0C: exp_rdata = m_data1;
      8'h10: exp_rdata = m_mask;
      8'h14: exp_rdata = {28'h0, m_irq};
      default: begin
        exp_rdata = 32'hDEAD_BEEF;
        exp_err   = 1'b1;
      end
    endcase

    if (tr.slverr !== exp_err) begin
      `uvm_error("SCB_ERR", $sformatf("PSLVERR mismatch on %s (exp=%0b)", tr.convert2string(), exp_err))
    end
    if (!tr.write && tr.rdata !== exp_rdata) begin
      `uvm_error("SCB_DATA", $sformatf("RDATA mismatch on %s (exp=0x%08h)", tr.convert2string(), exp_rdata))
    end
    if (exp_err) slverrs++;

    if (tr.write) begin
      case (tr.addr)
        8'h00: m_ctrl  = tr.wdata;
        8'h08: begin
          m_data0 = tr.wdata & m_mask;
          m_irq   = m_irq | tr.wdata[3:0];
        end
        8'h0C: m_data1 = tr.wdata & m_mask;
        8'h10: m_mask  = tr.wdata;
        8'h14: m_irq   = m_irq & ~tr.wdata[3:0];
        default: ;
      endcase
    end
    checked++;
  endfunction

  virtual function void check_phase(uvm_phase phase);
    super.check_phase(phase);
    if (checked != 18) begin
      `uvm_error("SCB_CNT", $sformatf("Expected 18 checked APB txns, got %0d", checked))
    end
    if (slverrs != 2) begin
      `uvm_error("SCB_SLVERR", $sformatf("Expected 2 PSLVERR responses, got %0d", slverrs))
    end
    `uvm_info("SCB_OK", $sformatf("APB_UVM_GOLDEN_PASS checked=%0d slverrs=%0d irq=0x%0h",
                                  checked, slverrs, m_irq), UVM_LOW)
  endfunction
endclass

class apb_agent extends uvm_agent;
  `uvm_component_utils(apb_agent)
  apb_sequencer sqr;
  apb_driver    drv;
  apb_monitor   mon;

  function new(string name = "apb_agent", uvm_component parent = null);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    sqr = apb_sequencer::type_id::create("sqr", this);
    drv = apb_driver::type_id::create("drv", this);
    mon = apb_monitor::type_id::create("mon", this);
  endfunction

  virtual function void connect_phase(uvm_phase phase);
    super.connect_phase(phase);
    drv.seq_item_port.connect(sqr.seq_item_export);
  endfunction
endclass

class apb_env extends uvm_env;
  `uvm_component_utils(apb_env)
  apb_agent      agt;
  apb_scoreboard scb;

  function new(string name = "apb_env", uvm_component parent = null);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    agt = apb_agent::type_id::create("agt", this);
    scb = apb_scoreboard::type_id::create("scb", this);
  endfunction

  virtual function void connect_phase(uvm_phase phase);
    super.connect_phase(phase);
    agt.mon.ap.connect(scb.imp);
  endfunction
endclass

class apb_smoke_test extends uvm_test;
  `uvm_component_utils(apb_smoke_test)
  apb_env env;

  function new(string name = "apb_smoke_test", uvm_component parent = null);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    apb_txn::type_id::set_type_override(apb_txn_ext::get_type());
    env = apb_env::type_id::create("env", this);
  endfunction

  virtual task run_phase(uvm_phase phase);
    apb_reg_seq seq;
    phase.raise_objection(this);
    seq = apb_reg_seq::type_id::create("seq");
    seq.start(env.agt.sqr);
    if (seq.override_seen != 18) begin
      `uvm_error("FACTORY", $sformatf("Expected 18 overridden apb_txn_ext items, got %0d", seq.override_seen))
    end
    #20;
    phase.drop_objection(this);
  endtask
endclass

module tb_apb_uvm;
  logic pclk = 1'b0;
  always #5 pclk = ~pclk;

  apb_if bus (pclk);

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
    uvm_config_db#(virtual apb_if)::set(null, "*", "vif", bus);
    run_test("apb_smoke_test");
  end
endmodule
