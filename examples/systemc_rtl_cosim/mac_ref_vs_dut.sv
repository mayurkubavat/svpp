// =============================================================================
// examples/systemc_rtl_cosim/mac_ref_vs_dut.sv
// Golden Reference vs RTL DUT (and Buggy DUT) for `sv++ diff-traces` Equivalence
// =============================================================================
`timescale 1ns/1ps

module mac_pipe #(
    parameter bit INJECT_SAT_BUG = 1'b0
) (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        valid_i,
    input  logic [7:0]  a_i,
    input  logic [7:0]  b_i,
    output logic        valid_o,
    output logic [15:0] acc_o
);
  logic        s1_v;
  logic [15:0] s1_prod;

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      s1_v    <= 1'b0;
      s1_prod <= 16'h0;
      valid_o <= 1'b0;
      acc_o   <= 16'h0;
    end else begin
      s1_v    <= valid_i;
      s1_prod <= {8'h0, a_i} * {8'h0, b_i};
      valid_o <= s1_v;
      if (s1_v) begin
        automatic logic [16:0] sum = {1'b0, acc_o} + {1'b0, s1_prod};
        if (!INJECT_SAT_BUG && sum[16])
          acc_o <= 16'hFFFF; // saturating clamp
        else
          acc_o <= sum[15:0]; // wraps when INJECT_SAT_BUG=1
      end
    end
  end
endmodule

module tb_mac_cosim #(
    parameter bit INJECT_SAT_BUG = 1'b0
);
  logic        clk = 1'b0;
  logic        rst_n = 1'b0;
  logic        valid_i = 1'b0;
  logic [7:0]  a_i = 8'h0;
  logic [7:0]  b_i = 8'h0;
  logic        valid_o;
  logic [15:0] acc_o;

  always #5 clk = ~clk;

  mac_pipe #(.INJECT_SAT_BUG(INJECT_SAT_BUG)) dut (
    .clk     (clk),
    .rst_n   (rst_n),
    .valid_i (valid_i),
    .a_i     (a_i),
    .b_i     (b_i),
    .valid_o (valid_o),
    .acc_o   (acc_o)
  );

  initial begin
    rst_n = 1'b0;
    repeat (2) @(posedge clk);
    rst_n = 1'b1;
    for (int i = 0; i < 12; i++) begin
      @(negedge clk);
      valid_i = 1'b1;
      a_i     = 8'(8'h80 + i * 8);
      b_i     = 8'(8'h40 + i * 4);
    end
    @(negedge clk);
    valid_i = 1'b0;
    repeat (4) @(posedge clk);
    $display("MAC_COSIM_DONE bug=%0d acc=0x%04h", INJECT_SAT_BUG, acc_o);
    $finish;
  end
endmodule
