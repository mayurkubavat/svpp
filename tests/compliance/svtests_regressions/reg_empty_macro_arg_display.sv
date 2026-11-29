/*
:name: reg_empty_macro_arg_display
:description: Regression for empty macro argument expansion in $display (zero crash)
:tags: 22.5.1 21.2.1
:type: simulation elaboration parsing
*/
`define MACRO_DISP(a=5,b="B",c) initial $display(":assert: (%0d == 1)", a); initial $display(a,,b,,c);
module top();
  `MACRO_DISP(1, , 3)
endmodule
