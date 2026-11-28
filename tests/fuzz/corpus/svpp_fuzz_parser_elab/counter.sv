module counter #(parameter int W = 8) (
  input  logic         clk,
  input  logic         rst_n,
  output logic [W-1:0] q
);
  logic [W-1:0] nxt;
  always_comb nxt = q + 1'b1;
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) q <= '0;
    else        q <= nxt;
  end
endmodule

module top;
  logic clk = 0, rst_n = 0;
  logic [7:0] q;
  counter #(.W(8)) u0 (.clk(clk), .rst_n(rst_n), .q(q));
endmodule
