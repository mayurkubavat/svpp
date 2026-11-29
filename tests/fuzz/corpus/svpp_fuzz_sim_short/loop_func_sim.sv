module loop_func_sim;
  function automatic int fact(input int n);
    if (n <= 1) return 1;
    return n * fact(n - 1);
  endfunction

  int acc;
  initial begin
    acc = 0;
    for (int i = 0; i < 6; i++) begin
      acc = acc + fact(i);
    end
    case (acc[1:0])
      2'b00: acc = acc + 1;
      2'b01: acc = acc + 2;
      default: acc = acc + 3;
    endcase
    $finish;
  end
endmodule
