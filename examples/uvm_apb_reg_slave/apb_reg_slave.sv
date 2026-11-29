// =============================================================================
// examples/uvm_apb_reg_slave/apb_reg_slave.sv
// Synthesizable IEEE 1800-2023 APB3 Register Bank Slave (Golden RTL)
//
// Register map (byte offsets):
//   0x00 CTRL     (RW)  reset=32'h0000_0001
//   0x04 STATUS   (RO)  reflects {24'h0, irq_stat[3:0], 3'h0, ctrl[0]}
//   0x08 DATA0    (RW)  reset=32'h0000_0000
//   0x0C DATA1    (RW)  reset=32'h0000_0000
//   0x10 MASK     (RW)  reset=32'hFFFF_FFFF
//   0x14 IRQ_STAT (W1C) write-1-to-clear; latches bits when DATA0[3:0] written non-zero
//   others        -> PSLVERR=1'b1
// =============================================================================
`timescale 1ns/1ps

module apb_reg_slave (
    input  logic        pclk,
    input  logic        presetn,
    input  logic        psel,
    input  logic        penable,
    input  logic        pwrite,
    input  logic [7:0]  paddr,
    input  logic [31:0] pwdata,
    output logic [31:0] prdata,
    output logic        pready,
    output logic        pslverr
);
  logic [31:0] reg_ctrl;
  logic [31:0] reg_data0;
  logic [31:0] reg_data1;
  logic [31:0] reg_mask;
  logic [3:0]  reg_irq_stat;

  wire access_valid = psel && penable;
  assign pready = 1'b1;

  always_ff @(posedge pclk or negedge presetn) begin
    if (!presetn) begin
      reg_ctrl     <= 32'h0000_0001;
      reg_data0    <= 32'h0000_0000;
      reg_data1    <= 32'h0000_0000;
      reg_mask     <= 32'hFFFF_FFFF;
      reg_irq_stat <= 4'h0;
    end else if (access_valid && pwrite) begin
      case (paddr)
        8'h00: reg_ctrl  <= pwdata;
        8'h04: ; // RO — writes ignored
        8'h08: begin
          reg_data0    <= pwdata & reg_mask;
          reg_irq_stat <= reg_irq_stat | pwdata[3:0];
        end
        8'h0C: reg_data1    <= pwdata & reg_mask;
        8'h10: reg_mask     <= pwdata;
        8'h14: reg_irq_stat <= reg_irq_stat & ~pwdata[3:0]; // W1C
        default: ;
      endcase
    end
  end

  always_comb begin
    prdata  = 32'h0000_0000;
    pslverr = 1'b0;
    if (psel) begin
      case (paddr)
        8'h00: prdata = reg_ctrl;
        8'h04: prdata = {24'h0, reg_irq_stat, 3'h0, reg_ctrl[0]};
        8'h08: prdata = reg_data0;
        8'h0C: prdata = reg_data1;
        8'h10: prdata = reg_mask;
        8'h14: prdata = {28'h0, reg_irq_stat};
        default: begin
          prdata  = 32'hDEAD_BEEF;
          pslverr = 1'b1;
        end
      endcase
    end
  end
endmodule
