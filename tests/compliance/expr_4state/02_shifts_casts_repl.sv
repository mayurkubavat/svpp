// oracle: verilator
// IEEE 1800-2023 §11.4.10 / §11.4.12 / §11.7 / §6.24.1: Shifts, casts, $signed/$unsigned, replication, power.
module top;
  localparam logic [3:0]        LP_UPOW_NEG = 4'b1111 ** -32'sd1;
  localparam logic signed [3:0] LP_SPOW_NEG = -4'sd1 ** -32'sd1;
  localparam logic [3:0]        LP_1POW_NEG = 4'd1 ** -32'sd3;

  logic [3:0] ua, ub;
  logic signed [3:0] sa, sb;
  logic [7:0] y1, y2, y3, y4, y5, y6, y7, y8;
  logic [7:0] c1, c2, c3, c4, c5, c6;
  logic [7:0] rep1, rep2;
  logic [3:0] pw_self;
  logic [7:0] pw_ctx;

  initial begin
    ua = 4'b1010;  // 10
    ub = 4'h3;
    sa = -4'sd8;   // 4'sb1000
    sb = -4'sd1;   // 4'sb1111

    // Logical right shift (>>) vs arithmetic right shift (>>>), context vs self-determined
    y1 = sa >>> 1;                  // signed ctx 8-bit: 8'hF8 >>> 1 = 8'hFC
    y2 = {4'h0, sa >>> 1};          // self-det 4-bit: 4'b1100 -> 8'h0C
    y3 = sa >> 1;                   // signed ctx 8-bit: 8'hF8 >> 1 = 8'h7C
    y4 = {4'h0, sa >> 1};           // self-det 4-bit: 4'b0100 -> 8'h04
    y5 = (sa >>> 1) + 8'd0;         // outer + unsigned forces unsigned shift: 8'h08 >>> 1 = 8'h04
    y6 = ua << 2;                   // context 8-bit: 8'h0A << 2 = 8'h28
    y7 = {4'h0, ua << 2};           // self-det 4-bit: 4'h8 -> 8'h08
    y8 = ua >> sb;                  // negative shift amount treated UNSIGNED (15 >= 8 -> 0)

    // $signed / $unsigned and size/sign/type casts
    c1 = $signed(ua);               // 4'b1010 -> 4'sb1010 (-6) -> sign-ext 8'hFA
    c2 = $unsigned(sa);             // 4'sb1000 -> 4'b1000 (8) -> zero-ext 8'h08
    c3 = signed'(ua);               // 4'sb1010 -> sign-ext 8'hFA
    c4 = unsigned'(sa);             // 4'b1000 -> zero-ext 8'h08
    c5 = 8'(4'hF + 4'h1);           // size cast context width 8 -> 8'h10
    c6 = 4'(8'hAB);                 // truncating size cast -> 4'hB -> 8'h0B

    // Replication: zero replication {0{x}} and self-determined inner expression {N{a+b}}
    rep1 = {4'hA, {0{ua}}, 4'h5};   // 8'hA5 (0 bits from {0{ua}})
    rep2 = {2{4'hF + 4'h1}};        // inner 4'hF+4'h1 is self-det 4-bit (4'h0) -> 8'h00

    // Power operator: self-det width = width(LHS), NOT max(LHS, RHS)
    pw_self = 4'd2 ** 8'd3;
    pw_ctx  = 8'd0 + (4'd2 ** 4'd5);

    $display("sh=%h,%h,%h,%h,%h,%h,%h,%h", y1, y2, y3, y4, y5, y6, y7, y8);
    $display("cast=%h,%h,%h,%h,%h,%h", c1, c2, c3, c4, c5, c6);
    $display("repl=%h,%h", rep1, rep2);
    $display("pow=%b,%b,%h", (4'd2 ** 8'd3), pw_self, pw_ctx);
    $display("pow_neg=%h,%h,%h,%h,%h,%h,%h",
             (4'b1111 ** -32'sd1),
             (-4'sd1 ** -32'sd1),
             (-4'sd1 ** -32'sd2),
             (4'd1 ** -32'sd3),
             LP_UPOW_NEG, LP_SPOW_NEG, LP_1POW_NEG);
    $finish;
  end
endmodule
