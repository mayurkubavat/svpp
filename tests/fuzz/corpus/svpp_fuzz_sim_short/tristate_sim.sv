module tristate_sim;
  logic oe_a = 0, oe_b = 0;
  logic [7:0] drv_a = 8'hA5, drv_b = 8'h5A;
  tri [7:0] bus;

  assign bus = oe_a ? drv_a : 8'hzz;
  assign bus = oe_b ? drv_b : 8'hzz;

  initial begin
    #5 oe_a = 1;
    #5 oe_b = 1;
    #5 oe_a = 0;
    #5 $finish;
  end
endmodule
