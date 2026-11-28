module counter_sim;
  logic clk = 0;
  logic rst_n = 0;
  logic [7:0] count = 0;

  always #5 clk = ~clk;

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) count <= 8'h00;
    else count <= count + 8'h01;
  end

  initial begin
    #7 rst_n = 1;
    #50;
    $display("count=%0d", count);
    $finish;
  end
endmodule
