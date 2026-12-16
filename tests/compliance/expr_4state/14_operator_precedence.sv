// oracle: verilator
// IEEE 1800-2023 §11.3.2, Table 11-2.
// Read each three-value row as written, IEEE grouping, alternate grouping.
// The first two values should agree. The third must differ to expose a grouping error.
module top;
  // Parameter evaluation must follow the same rules as procedural expressions.
  localparam int POWER = 2 ** 3 ** 2;
  localparam int NEGATED_BASE = -2 ** 2;
  localparam int SHIFT = 1 << 1 + 2;
  localparam int CHOICE = 1 ? 0 : 1 ? 2 : 3;
  localparam int MASK_TEST = 4 & 4 == 4;
  localparam int IMPLICATION = 0 -> 1 -> 0;
  localparam int MIXED_LOGIC = 0 -> 1 <-> 0;
  localparam int WILDCARD = 4'b1010 & 4'b1000 ==? 4'b1???;

  integer a, b, c;
  logic [3:0] mask;

  initial begin
    a = 2;
    b = 3;
    c = 2;
    mask = 4'b1010;

    // Unary minus binds to the base. Exponentiation groups left to right.
    $display("unary-power=%0d,%0d,%0d", -a ** c, (-a) ** c, -(a ** c));
    $display("power-chain=%0d,%0d,%0d", a ** b ** c, (a ** b) ** c, a ** (b ** c));
    $display("mul-power=%0d,%0d,%0d", a * b ** c, a * (b ** c), (a * b) ** c);
    $display("div-mul=%0d,%0d,%0d", 24 / 4 * 2, (24 / 4) * 2, 24 / (4 * 2));
    $display("add-mul=%0d,%0d,%0d", a + b * c, a + (b * c), (a + b) * c);
    $display("sub-chain=%0d,%0d,%0d", 10 - a - b, (10 - a) - b, 10 - (a - b));

    // The addition changes the shift count. The shift completes before comparison.
    $display("shift-add=%0d,%0d,%0d", 1 << 1 + 2, 1 << (1 + 2), (1 << 1) + 2);
    $display("shift-lt=%0d,%0d,%0d", 1 << 2 < 4, (1 << 2) < 4, 1 << (2 < 4));
    $display("eq-lt=%0d,%0d,%0d", 2 == 3 < 4, 2 == (3 < 4), (2 == 3) < 4);

    // To compare a masked value, put parentheses around the bitwise AND.
    $display("and-eq=%0d,%0d,%0d", 4 & 4 == 4, 4 & (4 == 4), (4 & 4) == 4);
    $display("and-wild=%0d,%0d,%0d", mask & 4'b1000 ==? 4'b1???,
             mask & (4'b1000 ==? 4'b1???), (mask & 4'b1000) ==? 4'b1???);
    $display("xor-and=%0d,%0d,%0d", 1 ^ 2 & 2, 1 ^ (2 & 2), (1 ^ 2) & 2);
    $display("or-xor=%0d,%0d,%0d", 1 | 2 ^ 3, 1 | (2 ^ 3), (1 | 2) ^ 3);
    $display("bit-or-log-and=%0d,%0d,%0d", 1 | 1 && 0, (1 | 1) && 0, 1 | (1 && 0));
    $display("log-or-and=%0d,%0d,%0d", 1 || 1 && 0, 1 || (1 && 0), (1 || 1) && 0);

    // A conditional binds more tightly than implication. Both associate to the right.
    $display("or-choice=%0d,%0d,%0d", 1 || 0 ? 4 : 5, (1 || 0) ? 4 : 5, 1 || (0 ? 4 : 5));
    $display("choice-chain=%0d,%0d,%0d", 1 ? 0 : 1 ? 2 : 3,
             1 ? 0 : (1 ? 2 : 3), (1 ? 0 : 1) ? 2 : 3);
    $display("implies-choice=%0d,%0d,%0d", 0 -> 1 ? 0 : 1,
             0 -> (1 ? 0 : 1), (0 -> 1) ? 0 : 1);
    $display("implies-chain=%0d,%0d,%0d", 0 -> 1 -> 0, 0 -> (1 -> 0), (0 -> 1) -> 0);
    $display("implies-iff=%0d,%0d,%0d", 0 -> 1 <-> 0, 0 -> (1 <-> 0), (0 -> 1) <-> 0);

    $display("folded=%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d",
             POWER, NEGATED_BASE, SHIFT, CHOICE, MASK_TEST, IMPLICATION, MIXED_LOGIC, WILDCARD);
    $finish;
  end
endmodule
