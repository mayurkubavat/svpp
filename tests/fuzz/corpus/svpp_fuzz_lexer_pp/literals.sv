// Line comment
/* Block comment */
module lit_test;
  logic [15:0] a = 16'hA5_xz;
  logic [7:0]  b = 8'sb1010_0101;
  logic [3:0]  c = '1;
  logic [3:0]  d = '0;
  logic [3:0]  e = 'x;
  logic [3:0]  f = 'z;
  int \escaped.id[0] = 42;
  string s = "hello\nworld";
  int arr[2] = '{1, 2};
endmodule
