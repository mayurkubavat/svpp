// Cycle-accurate differential testbench for lowRISC Ibex `ibex_compressed_decoder`.
// Drives directed RV32C (Zca + Zcb), 32-bit pass-through, and illegal 16-bit encodings
// plus 256 LFSR randomized instruction words and logs every decoded output bit-for-bit.
module tb_ibex_compressed_decoder;
  import ibex_pkg::*;

  logic        clk_i;
  logic        rst_ni;
  logic        valid_i;
  logic        id_in_ready_i;
  logic [31:0] instr_i;
  logic [31:0] instr_o;
  logic        is_compressed_o;
  instr_exp_e  gets_expanded_o;
  logic        flush_expanded_i;
  logic        illegal_instr_o;

  ibex_compressed_decoder #(
    .RV32ZC(ibex_pkg::RV32ZcaZcb),
    .ResetAll(1'b0),
    .BaseIsa(ibex_pkg::BaseIsaRV32I)
  ) u_cdec (
    .clk_i(clk_i),
    .rst_ni(rst_ni),
    .valid_i(valid_i),
    .id_in_ready_i(id_in_ready_i),
    .instr_i(instr_i),
    .cheriot_enable_i(ibex_pkg::IbexMuBiOff),
    .instr_o(instr_o),
    .is_compressed_o(is_compressed_o),
    .gets_expanded_o(gets_expanded_o),
    .flush_expanded_i(flush_expanded_i),
    .illegal_instr_o(illegal_instr_o)
  );

  logic [31:0] lfsr;
  int cyc;

  task automatic eval_instr(input logic [31:0] raw);
    begin
      instr_i = raw;
      #1;
      $display("CDEC c=%0d in=%08x out=%08x comp=%0d ill=%0d exp=%0d",
               cyc, instr_i, instr_o, is_compressed_o, illegal_instr_o, gets_expanded_o);
      cyc = cyc + 1;
    end
  endtask

  initial begin
    clk_i            = 1'b0;
    rst_ni           = 1'b1;
    valid_i          = 1'b1;
    id_in_ready_i    = 1'b1;
    flush_expanded_i = 1'b0;
    instr_i          = 32'h0000_0013;
    lfsr             = 32'hDEAD_BEEF;
    cyc              = 0;

    // Directed RV32C Quadrant 0 (C0): illegal 0, C.ADDI4SPN, C.LW, C.SW, Zcb C.LBU/C.LHU/C.SB/C.SH
    eval_instr(32'h0000_0000);  // illegal 16-bit 0
    eval_instr(32'h0000_0044);  // C.ADDI4SPN x9, sp, 4
    eval_instr(32'h0000_4108);  // C.LW x10, 0(x10)
    eval_instr(32'h0000_C108);  // C.SW x10, 0(x10)
    eval_instr(32'h0000_8000);  // Zcb C.LBU
    eval_instr(32'h0000_8400);  // Zcb C.LHU
    eval_instr(32'h0000_8800);  // Zcb C.SB
    eval_instr(32'h0000_8C00);  // Zcb C.SH

    // Directed Quadrant 1 (C1): C.NOP, C.ADDI, C.JAL, C.LI, C.ADDI16SP, C.LUI, C.SRLI, C.SRAI,
    // C.ANDI, C.SUB, C.XOR, C.OR, C.AND, C.J, C.BEQZ, C.BNEZ, Zcb C.ZEXT/C.SEXT/C.NOT/C.MUL
    eval_instr(32'h0000_0001);  // C.NOP
    eval_instr(32'h0000_0505);  // C.ADDI x10, 1
    eval_instr(32'h0000_2025);  // C.JAL
    eval_instr(32'h0000_4581);  // C.LI x11, 0
    eval_instr(32'h0000_6105);  // C.ADDI16SP
    eval_instr(32'h0000_6505);  // C.LUI x10, 1
    eval_instr(32'h0000_8085);  // C.SRLI x9, 1
    eval_instr(32'h0000_8485);  // C.SRAI x9, 1
    eval_instr(32'h0000_889D);  // C.ANDI x9, 7
    eval_instr(32'h0000_8C89);  // C.SUB x9, x10
    eval_instr(32'h0000_8CA9);  // C.XOR x9, x10
    eval_instr(32'h0000_8CC9);  // C.OR  x9, x10
    eval_instr(32'h0000_8CE9);  // C.AND x9, x10
    eval_instr(32'h0000_9C61);  // Zcb C.ZEXT.B
    eval_instr(32'h0000_9C65);  // Zcb C.SEXT.B
    eval_instr(32'h0000_9C69);  // Zcb C.ZEXT.H
    eval_instr(32'h0000_9C6D);  // Zcb C.SEXT.H
    eval_instr(32'h0000_9C75);  // Zcb C.NOT
    eval_instr(32'h0000_9CC9);  // Zcb C.MUL
    eval_instr(32'h0000_A009);  // C.J
    eval_instr(32'h0000_C105);  // C.BEQZ
    eval_instr(32'h0000_E105);  // C.BNEZ

    // Directed Quadrant 2 (C2): C.SLLI, C.LWSP, C.JR, C.MV, C.EBREAK, C.JALR, C.ADD, C.SWSP
    eval_instr(32'h0000_050A);  // C.SLLI x10, 2
    eval_instr(32'h0000_4512);  // C.LWSP x10, 4(sp)
    eval_instr(32'h0000_8082);  // C.JR x1
    eval_instr(32'h0000_852E);  // C.MV x10, x11
    eval_instr(32'h0000_9002);  // C.EBREAK
    eval_instr(32'h0000_9502);  // C.JALR x10
    eval_instr(32'h0000_952E);  // C.ADD x10, x11
    eval_instr(32'h0000_C22A);  // C.SWSP x10, 4(sp)

    // Directed 32-bit uncompressed pass-through (bits [1:0] == 2'b11)
    eval_instr(32'h0010_0093);  // ADDI x1, x0, 1
    eval_instr(32'h0020_81B3);  // ADD  x3, x1, x2
    eval_instr(32'h1234_5037);  // LUI  x0, 0x12345

    // 256 LFSR randomized instructions across all 4 quadrants (C0, C1, C2, and 32-bit)
    for (int r = 0; r < 256; r = r + 1) begin
      lfsr = {lfsr[30:0], lfsr[31] ^ lfsr[21] ^ lfsr[1] ^ lfsr[0]};
      eval_instr({lfsr[31:2], r[1:0]});
    end

    $display("CDEC_DONE total=%0d", cyc);
    $finish;
  end
endmodule
