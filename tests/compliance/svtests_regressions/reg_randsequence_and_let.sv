/*
:name: reg_randsequence_and_let
:description: Regression for IEEE §18.17 randsequence, §18.16 randcase, and §11.12 let
:tags: 11.12 18.16 18.17
:type: simulation elaboration parsing
*/
function automatic int run_rs();
  int x = 0;
  randsequence(main)
    main : first second;
    first : { x = x + 4; };
    second : { x = x + 6; };
  endsequence
  return x;
endfunction

module top();
  let add2(a, b) = a + b;
  initial begin
    $display(":assert: (%0d == 10)", run_rs());
    $display(":assert: (%0d == 15)", add2(.a(7), .b(8)));
  end
endmodule
