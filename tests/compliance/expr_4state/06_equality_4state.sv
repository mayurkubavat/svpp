// IEEE 1800-2023 §11.4.4 / §11.4.5 / §11.4.6: Logical, case, wildcard equality & 4-state relational.
module top;
  logic [3:0] a, b;
  logic signed [3:0] sx, sz;
  logic signed [7:0] sx8, sz8;

  initial begin
    // Logical equality (==, !=): returns X on ambiguous unknown, 0/1 when known mismatch
    a = 4'b101x; b = 4'b0010;
    $display("leq=%b%b%b%b%b%b",
             (4'b1010 == 4'b1010), (4'b1010 == 4'b1011),
             (4'b101x == 4'b1010), (4'b101x != 4'b1010),
             (a == b), (a != b));
    $display("leq_z=%b%b%b%b",
             (1'bx == 1'bx), (1'bz == 1'bz), (1'bx == 1'bz), (4'b10z0 == 4'b1000));

    // Case equality (===, !==): exact 4-state comparison, NEVER returns X
    $display("ceq=%b%b%b%b%b%b",
             (4'b10xz === 4'b10xz), (4'b10xz === 4'b10zx),
             (4'b10xz !== 4'b10zx), (1'bx === 1'bx),
             (1'bz === 1'bz), (1'bx === 1'bz));

    // Signed extension of X/Z MSB during comparison
    sx  = 4'sbx010;
    sx8 = 8'sbxxxx_x010;
    sz  = 4'sbz010;
    sz8 = 8'sbzzzz_z010;
    $display("ceq_sext=%b%b%b%b",
             (sx === sx8), (sz === sz8),
             (sx === 8'sb0000_x010), (sz === 8'sb0000_z010));

    // Wildcard equality (==?, !=?): RHS X/Z/? is don't-care, LHS X/Z is NOT don't-care
    $display("weq=%b%b%b%b%b%b",
             (4'b1010 ==? 4'b1x?0), (4'b1010 !=? 4'b1x?0),
             (4'b1x10 ==? 4'b1?10), (4'b1x10 ==? 4'b1010),
             (4'b1x10 ==? 4'b0010), (4'b1z10 !=? 4'b1010));

    // Relational with X/Z -> 1'bx
    $display("rel_xz=%b%b%b%b%b%b",
             (4'b001x < 4'b1111), (4'b001x <= 4'b1111),
             (4'b001x > 4'b0000), (4'b001x >= 4'b0000),
             (4'b00z0 < 4'b1111), (4'sb1000 < 4'sb000x));
    $finish;
  end
endmodule
