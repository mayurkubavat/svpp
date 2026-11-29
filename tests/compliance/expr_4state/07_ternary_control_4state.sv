// oracle-note: insim (insim zero-extends signed 4'sb1010 in ambiguous ternary instead of sign-extending per IEEE 1800 §11.4.11)
// IEEE 1800-2023 §11.4.11 / §12.4 / §12.7.4: Ternary 4-state bit-by-bit merge & if/while with X/Z.
module top;
  logic [7:0] m1, m2, m3, m4, m5, m6;
  logic [3:0] a, b;
  integer cnt;

  initial begin
    a = 4'b1010;
    b = 4'b1100;

    // Ternary with 1'bx / 1'bz selector: IEEE §11.4.11 bit-by-bit merge
    // Matching 0/0 -> 0, 1/1 -> 1; differing or X/Z mismatch -> X
    m1 = 1'bx ? 8'b1010_01xz : 8'b1100_01zx;
    m2 = 1'bz ? 8'b1111_0000 : 8'b1010_0101;
    // Multi-bit selector: 2'b1x / 2'b1z is TRUE (contains a 1), 2'b0x / 2'b0z is AMBIGUOUS (merge!)
    m3 = 2'b1x ? 8'hA5 : 8'h5A;
    m4 = 2'b1z ? 8'hA5 : 8'h5A;
    m5 = 2'b0x ? 8'b1010_1100 : 8'b1010_0011;
    m6 = 2'b0z ? 8'b0011_1100 : 8'b0011_0011;

    $display("tern_x=%b", m1);
    $display("tern_z=%b", m2);
    $display("tern_mb=%h,%h,%b,%b", m3, m4, m5, m6);

    // Ternary width/signedness promotion under ambiguous selector
    $display("tern_promo=%b,%b",
             (1'bx ? 4'sb1010 : 8'sb1111_1010),
             (1'bx ? 4'sb1010 : 8'b1111_1010));

    // if (1'bx / 1'bz / 2'b0x / 2'b0z) MUST take the else branch; if (2'b1x / 2'b1z) takes then!
    if (1'bx)  $display("if_x=then");  else $display("if_x=else");
    if (1'bz)  $display("if_z=then");  else $display("if_z=else");
    if (2'b0x) $display("if_0x=then"); else $display("if_0x=else");
    if (2'b0z) $display("if_0z=then"); else $display("if_0z=else");
    if (2'b1x) $display("if_1x=then"); else $display("if_1x=else");
    if (2'b1z) $display("if_1z=then"); else $display("if_1z=else");

    // while (1'bx) and while (1'bz) execute 0 iterations
    cnt = 0;
    while (1'bx) cnt = cnt + 1;
    while (1'bz) cnt = cnt + 1;
    $display("while_cnt=%0d", cnt);
    $finish;
  end
endmodule
