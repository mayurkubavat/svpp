// oracle: verilator
// IEEE 1800-2023 §11.4.4 / §11.4.5 / §11.4.11: Relational comparisons, equality, and ternary promotion.
module top;
  logic [3:0] ua, ub;
  logic signed [3:0] sa, sb;
  logic [7:0] u8;
  logic signed [7:0] s8;
  logic [7:0] t1, t2, t3, t4;
  bit sel;

  initial begin
    ua = 4'b1111;   // 15
    ub = 4'b0001;   // 1
    sa = -4'sd1;    // 4'sb1111
    sb = 4'sd1;     // 4'sb0001
    u8 = 8'hFF;     // 255
    s8 = -8'sd1;    // 8'sb1111_1111

    // Relational: signed vs unsigned vs mixed
    $display("rel_ss=%b%b%b%b", (sa < sb), (sa <= sb), (sa > sb), (sa >= sb));
    $display("rel_su=%b%b%b%b", (sa < ub), (sa <= ub), (sa > ub), (sa >= ub));
    $display("rel_uu=%b%b%b%b", (ua < ub), (ua <= ub), (ua > ub), (ua >= ub));
    $display("rel_w=%b%b%b%b",  (sa < s8), (sa <= s8), (sa < u8), (sa == s8));

    // Equality width & signedness
    $display("eq_w=%b%b%b%b",
             (sa == s8),          // both signed: -1 == -1 -> 1
             (sa == u8),          // mixed -> unsigned: 8'h0F == 8'hFF -> 0
             ((4'hF + 4'h1) == 8'h10),  // cmp context width = 8: 8'h10 == 8'h10 -> 1
             (sa === s8));        // both signed: -1 === -1 -> 1

    // Ternary width & signedness promotion
    sel = 1'b1;
    t1 = sel ? sa : sb;           // both signed -> sign-ext 8'hFF
    t2 = sel ? sa : ub;           // mixed -> unsigned -> zero-ext 8'h0F
    t3 = sel ? (ua + ub) : 8'h00; // context 8-bit propagates into arms -> 8'h10
    sel = 1'b0;
    t4 = sel ? u8 : sa;           // mixed -> unsigned -> zero-ext 8'h0F
    $display("tern=%h,%h,%h,%h", t1, t2, t3, t4);
    $finish;
  end
endmodule
