`timescale 1ns/1ps

module cocotb_sv_features #(
  parameter int WIDTH = 8
) (
  input  logic             clk,
  input  logic             rst_n,
  input  logic [WIDTH-1:0] din,
  output logic [WIDTH-1:0] dout
);
  logic [7:0] arr2d [0:1][0:1];
  real        r_sig;
  string      str_sig;

  genvar g;
  generate
    for (g = 0; g < 2; g = g + 1) begin : gen_lane
      logic [7:0] lane_reg;
      always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) lane_reg <= '0;
        else        lane_reg <= din + g[7:0];
      end
    end
  endgenerate

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) dout <= '0;
    else        dout <= din + 8'd1;
  end
endmodule
