/*
:name: reg_begin_keywords_and_attrs
:description: Regression for `begin_keywords "1364-2001", attributes (* ... *), and octal literals
:tags: 5.6.4 5.7.1 5.12
:type: simulation elaboration parsing
*/
`begin_keywords "1364-2001"
(* keep = 1 *)
module top();
  reg logic;
  reg [31:0] oct;
  initial begin
    logic = 1'b1;
    oct = 'o7460;
    $display(":assert: (%0d == 1)", logic);
    $display(":assert: (%0d == 3888)", oct);
  end
endmodule
`end_keywords
