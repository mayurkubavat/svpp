// Cycle-accurate differential testbench for lowRISC Ibex `ibex_alu` (full RV32B=RV32BFull!).
// Sweeps every RV32I + RV32B (Zba/Zbb/Zbc/Zbs/Zbkb/Zbkx) ALU operation plus multdiv adder path
// across directed corner values and 256 LFSR randomized (op, operand_a, operand_b) tuples.
module tb_ibex_alu;
  import ibex_pkg::*;

  alu_op_e     operator_i;
  logic [31:0] operand_a_i;
  logic [31:0] operand_b_i;
  logic [32:0] multdiv_operand_a_i;
  logic [32:0] multdiv_operand_b_i;
  logic        multdiv_sel_i;

  logic [31:0] adder_result_o;
  logic [33:0] adder_result_ext_o;
  logic [31:0] result_o;
  logic        comparison_result_o;
  logic        is_equal_result_o;

  ibex_alu #(
    .RV32B(ibex_pkg::RV32BFull)
  ) u_alu (
    .operator_i(operator_i),
    .operand_a_i(operand_a_i),
    .operand_b_i(operand_b_i),
    .multdiv_operand_a_i(multdiv_operand_a_i),
    .multdiv_operand_b_i(multdiv_operand_b_i),
    .multdiv_sel_i(multdiv_sel_i),
    .adder_result_o(adder_result_o),
    .adder_result_ext_o(adder_result_ext_o),
    .result_o(result_o),
    .comparison_result_o(comparison_result_o),
    .is_equal_result_o(is_equal_result_o)
  );

  localparam int NumOps = 49;
  alu_op_e ops [NumOps];

  logic [31:0] lfsr;
  int cyc;

  task automatic eval_alu(input alu_op_e op, input logic [31:0] a, input logic [31:0] b,
                          input logic md_sel, input logic [32:0] mda, input logic [32:0] mdb);
    begin
      operator_i          = op;
      operand_a_i         = a;
      operand_b_i         = b;
      multdiv_sel_i       = md_sel;
      multdiv_operand_a_i = mda;
      multdiv_operand_b_i = mdb;
      #1;
      $display("ALU c=%0d op=%0d a=%08x b=%08x res=%08x add=%08x ext=%09x cmp=%0d eq=%0d",
               cyc, operator_i, operand_a_i, operand_b_i, result_o, adder_result_o,
               adder_result_ext_o, comparison_result_o, is_equal_result_o);
      cyc = cyc + 1;
    end
  endtask

  initial begin
    ops[0]  = ALU_ADD;    ops[1]  = ALU_SUB;    ops[2]  = ALU_XOR;    ops[3]  = ALU_OR;
    ops[4]  = ALU_AND;    ops[5]  = ALU_XNOR;   ops[6]  = ALU_ORN;    ops[7]  = ALU_ANDN;
    ops[8]  = ALU_SRA;    ops[9]  = ALU_SRL;    ops[10] = ALU_SLL;    ops[11] = ALU_ROR;
    ops[12] = ALU_ROL;    ops[13] = ALU_REV8;   ops[14] = ALU_BREV8;  ops[15] = ALU_ORCB;
    ops[16] = ALU_ZIP;    ops[17] = ALU_UNZIP;  ops[18] = ALU_XPERM4; ops[19] = ALU_XPERM8;
    ops[20] = ALU_SH1ADD; ops[21] = ALU_SH2ADD; ops[22] = ALU_SH3ADD;
    ops[23] = ALU_LT;     ops[24] = ALU_LTU;    ops[25] = ALU_GE;     ops[26] = ALU_GEU;
    ops[27] = ALU_EQ;     ops[28] = ALU_NE;     ops[29] = ALU_MIN;    ops[30] = ALU_MINU;
    ops[31] = ALU_MAX;    ops[32] = ALU_MAXU;   ops[33] = ALU_PACK;   ops[34] = ALU_PACKH;
    ops[35] = ALU_SEXTB;  ops[36] = ALU_SEXTH;  ops[37] = ALU_CLZ;    ops[38] = ALU_CTZ;
    ops[39] = ALU_CPOP;   ops[40] = ALU_SLT;    ops[41] = ALU_SLTU;   ops[42] = ALU_BSET;
    ops[43] = ALU_BCLR;   ops[44] = ALU_BINV;   ops[45] = ALU_BEXT;   ops[46] = ALU_CLMUL;
    ops[47] = ALU_CLMULR; ops[48] = ALU_CLMULH;

    lfsr = 32'h8BAD_F00D;
    cyc  = 0;

    // 1. Directed sweep of ALL 49 RV32I+RV32B ops with signed/unsigned edge operands
    for (int i = 0; i < NumOps; i = i + 1) begin
      eval_alu(ops[i], 32'h8000_0005, 32'h7FFF_FFF3, 1'b0, 33'd0, 33'd0);
      eval_alu(ops[i], 32'h0000_0000, 32'hFFFF_FFFF, 1'b0, 33'd0, 33'd0);
      eval_alu(ops[i], 32'hA55A_C33C, 32'h0000_0007, 1'b0, 33'd0, 33'd0);
    end

    // 2. Multdiv shared adder path
    eval_alu(ALU_ADD, 32'h0, 32'h0, 1'b1, 33'h1_2345_6789, 33'h0_FEDC_BA98);
    eval_alu(ALU_ADD, 32'h0, 32'h0, 1'b1, 33'h1_FFFF_FFFF, 33'h1_0000_0001);

    // 3. 256 LFSR randomized (op, a, b) tuples
    for (int r = 0; r < 256; r = r + 1) begin
      logic [31:0] a_v, b_v;
      int op_idx;
      lfsr = {lfsr[30:0], lfsr[31] ^ lfsr[21] ^ lfsr[1] ^ lfsr[0]};
      a_v  = lfsr;
      lfsr = {lfsr[30:0], lfsr[31] ^ lfsr[21] ^ lfsr[1] ^ lfsr[0]};
      b_v  = lfsr;
      op_idx = r % NumOps;
      eval_alu(ops[op_idx], a_v, b_v, 1'b0, 33'd0, 33'd0);
    end

    $display("ALU_DONE total=%0d", cyc);
    $finish;
  end
endmodule
