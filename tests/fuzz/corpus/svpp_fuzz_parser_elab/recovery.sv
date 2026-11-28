module bad_syntax;
  logic [7:0] a = ;
  always_ff @(posedge clk) begin
    if (a == ) b <= 1;
  end
  unknown_mod u1 (.x(1));
endmodule
