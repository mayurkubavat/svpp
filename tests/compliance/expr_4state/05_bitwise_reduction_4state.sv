// IEEE 1800-2023 §11.4.7 / §11.4.9 / §11.4.10: Bitwise, reduction, and logical 4-state truth tables.
module top;
  logic [3:0] vals;
  logic [3:0] v1, v2;
  integer i, j;

  initial begin
    vals = 4'b01xz;

    // Exhaustive 4x4 truth tables for &, |, ^, ~^, and unary ~
    for (i = 0; i < 4; i = i + 1) begin
      $display("not_%0d=%b", i, ~vals[i]);
      for (j = 0; j < 4; j = j + 1) begin
        $display("bw_%0d_%0d=%b%b%b%b", i, j,
                 (vals[i] & vals[j]),
                 (vals[i] | vals[j]),
                 (vals[i] ^ vals[j]),
                 (vals[i] ^~ vals[j]));
      end
    end

    // Controlling bits in multi-bit vectors
    v1 = 4'b01xz;
    v2 = 4'b10zx;
    $display("vec=%b,%b,%b,%b", (v1 & v2), (v1 | v2), (v1 ^ v2), (~v1));

    // All 6 reduction operators with controlling bits (0 for &/~&, 1 for |/~|, any X/Z for ^/~^)
    $display("red0=%b%b%b%b%b%b",
             (&4'b0x11), (~&4'b0x11), (|4'b1x00), (~|4'b1x00), (^4'b0x11), (~^4'b0x11));
    $display("red1=%b%b%b%b%b%b",
             (&4'b1x11), (~&4'b1x11), (|4'b0z00), (~|4'b0z00), (^4'b0z11), (~^4'b0z11));
    $display("red2=%b%b%b%b%b%b",
             (&4'b1111), (~&4'b1111), (|4'b0000), (~|4'b0000), (^4'b1010), (~^4'b1010));

    // Logical &&, ||, ! with controlling values & multi-bit vectors
    $display("log1=%b%b%b%b%b%b",
             (1'b0 && 1'bx), (1'b0 && 1'bz), (1'b1 && 1'bx),
             (1'b1 || 1'bx), (1'b1 || 1'bz), (1'b0 || 1'bx));
    $display("log2=%b%b%b%b%b%b",
             (!1'b0), (!1'b1), (!1'bx), (!1'bz), (!2'b1x), (!2'b0x));
    $display("log3=%b%b%b%b",
             (2'b1x && 2'b1z), (2'b0x && 2'b11), (2'b0x || 2'b1z), (2'b0x || 2'b00));
    $finish;
  end
endmodule
