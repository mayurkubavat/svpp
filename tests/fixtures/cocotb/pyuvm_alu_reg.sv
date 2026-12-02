`timescale 1ns/1ps

module pyuvm_alu_reg (
  input  logic        clk,
  input  logic        rst_n,
  // ALU datapath
  input  logic        alu_valid,
  input  logic [1:0]  alu_op,      // 0:ADD, 1:SUB, 2:XOR, 3:MUL
  input  logic [7:0]  alu_a,
  input  logic [7:0]  alu_b,
  output logic        alu_rvalid,
  output logic [15:0] alu_result,
  // Simple synchronous CSR bus
  input  logic        reg_en,
  input  logic        reg_wr,
  input  logic [7:0]  reg_addr,
  input  logic [31:0] reg_wdata,
  output logic [31:0] reg_rdata
);
  logic [31:0] ctrl_reg;
  logic [31:0] scratch_reg;

  genvar g;
  generate
    for (g = 0; g < 2; g = g + 1) begin : gen_lane
      logic [15:0] op_cnt;
      always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n)
          op_cnt <= 16'd0;
        else if (alu_valid && (alu_op[0] == g[0]))
          op_cnt <= op_cnt + 16'd1;
      end
    end
  endgenerate

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      alu_rvalid  <= 1'b0;
      alu_result  <= 16'd0;
      ctrl_reg    <= 32'h0000_0001;
      scratch_reg <= 32'h0000_0000;
      reg_rdata   <= 32'h0000_0000;
    end else begin
      alu_rvalid <= alu_valid;
      if (alu_valid) begin
        case (alu_op)
          2'd0: alu_result <= {8'd0, alu_a} + {8'd0, alu_b};
          2'd1: alu_result <= ({8'd0, alu_a} - {8'd0, alu_b}) & 16'h00FF;
          2'd2: alu_result <= {8'd0, alu_a ^ alu_b};
          2'd3: alu_result <= alu_a * alu_b;
        endcase
      end

      if (reg_en) begin
        if (reg_wr) begin
          if (reg_addr == 8'h00)      ctrl_reg    <= reg_wdata;
          else if (reg_addr == 8'h04) scratch_reg <= reg_wdata;
        end else begin
          if (reg_addr == 8'h00)      reg_rdata <= ctrl_reg;
          else if (reg_addr == 8'h04) reg_rdata <= scratch_reg;
          else                        reg_rdata <= 32'hDEAD_BEEF;
        end
      end
    end
  end
endmodule
