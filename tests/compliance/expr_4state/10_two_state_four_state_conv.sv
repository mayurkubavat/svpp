// IEEE 1800-2023 §6.11 / §6.24.1: 2-state (bit/int/byte) vs 4-state (logic/integer) conversions.
module top;
  logic [7:0] def_logic;
  bit   [7:0] def_bit;
  int         def_int;
  integer     def_integer;

  logic [7:0] l8;
  logic signed [3:0] sl4;
  bit   [7:0] b8;
  bit   [3:0] b4;
  byte        by;
  int         i32;
  integer     ig32;

  initial begin
    // Default initialization: 4-state starts as X, 2-state starts as 0
    $display("def=%b,%b,%h,%h", def_logic, def_bit, def_int, def_integer);

    // 4-state -> 2-state assignment maps X and Z to 0
    l8  = 8'b10x1_z10x;
    b8  = l8;
    by  = l8;
    i32 = l8;
    $display("4to2=%b,%h,%h", b8, by, i32);

    // Signed 4-state with X in MSB -> 2-state int
    sl4 = 4'sbx101;
    i32 = sl4;       // sign-extended MSB is X -> becomes 0 in 2-state!
    $display("s4to2_xmsb=%h", i32);

    sl4 = 4'sb1x0z;
    i32 = sl4;       // sign-extended MSB is 1 -> upper bits 1, X/Z bits -> 0!
    $display("s4to2_1msb=%h", i32);

    // 2-state -> 4-state assignment (unsigned zero-ext vs signed sign-ext)
    b4   = 4'b1010;
    l8   = b4;       // unsigned 2-state -> 8'h0A
    by   = -8'sd5;
    ig32 = by;       // signed 2-state -> 32'hFFFF_FFFB
    $display("2to4=%h,%h", l8, ig32);

    // Mixed 2-state + 4-state expression remains 4-state until assigned to 2-state!
    l8 = b8 + 8'b0000_00x0;
    $display("mix_expr=%b", l8);

    // Static cast to 2-state type converts X/Z -> 0
    $display("cast2=%h,%h", int'(4'b1x0z), byte'(8'b10xz_01zx));
    $finish;
  end
endmodule
