// IEEE 1800-2023 §11.4.3 / §11.4.10: 4-state X/Z propagation in arithmetic & shifts.
module top;
  logic [7:0] a, b, z;
  logic signed [7:0] sa, sb;
  logic [3:0] sh_x, sh_z;

  initial begin
    a = 8'b0011_01x0;
    b = 8'b0000_0010;
    z = 8'b0000_0000;
    sa = -8'sd10;
    sb = 8'sd0;
    sh_x = 4'b00x1;
    sh_z = 4'b00z1;

    // Any X/Z bit in arithmetic operand produces all-X of context width
    $display("add_x=%b sub_x=%b mul_x=%b", (a + b), (a - b), (a * b));
    $display("div_x=%b mod_x=%b umin_x=%b", (a / b), (a % b), (-a));
    $display("add_z=%b mul_z=%b", (8'b0000_00z1 + 8'd1), (8'b0000_00z0 * 8'd0));

    // Division & modulo by zero (unsigned & signed) -> all-X
    $display("div0=%b mod0=%b sdiv0=%b smod0=%b",
             (8'd15 / z), (8'd15 % z), (sa / sb), (sa % sb));

    // Shifts with X/Z in data (bit-preserving!) vs X/Z in shift amount (all-X!)
    $display("sh_data=%b,%b,%b,%b",
             (8'b10x1_z010 << 2),
             (8'b10x1_z010 >> 2),
             ($signed(4'bx100) >>> 2),
             ($signed(4'bz100) >>> 2));
    $display("sh_amt=%b,%b,%b,%b",
             (8'hA5 << sh_x),
             (8'hA5 >> sh_z),
             (sa >>> sh_x),
             (sa <<< sh_z));
    $finish;
  end
endmodule
