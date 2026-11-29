// oracle: verilator
// IEEE 1800-2023 §11.6 / §11.8: Context-determined width, signedness, mixed arithmetic & localparams.
module top;
  // Elaboration-time constant expressions with context width & signedness
  localparam logic [7:0] LP_CTX_ADD   = (4'hF + 4'h3) >> 1;
  localparam logic [7:0] LP_SELF_ADD  = {4'h0, 4'hF + 4'h3};
  localparam logic [7:0] LP_MIXED     = 4'sb1000 + 4'b0001;
  localparam logic [7:0] LP_SIGNED    = 4'sb1000 + 4'sb1111;
  localparam logic [7:0] LP_UMINUS    = -4'd1;
  localparam logic [7:0] LP_SELF_UMIN = {4'h0, -4'd1};

  logic [3:0] ua, ub;
  logic signed [3:0] sa, sb;
  logic [7:0] u8, r1, r2, r3, r4, r5, r6, r7, r8, r9, r10;
  logic signed [7:0] s8, sr1, sr2, sr3, sr4;
  logic [7:0] fill0, fill1;
  logic signed [7:0] sd_div, sd_mod;
  logic [7:0] ud_div, ud_mod;

  initial begin
    $display("lp=%h,%h,%h,%h,%h,%h",
             LP_CTX_ADD, LP_SELF_ADD, LP_MIXED, LP_SIGNED, LP_UMINUS, LP_SELF_UMIN);

    ua = 4'hF;
    ub = 4'h3;
    sa = -4'sd8;  // 4'sb1000
    sb = -4'sd1;  // 4'sb1111
    u8 = 8'd10;
    s8 = -8'sd10;

    // Context-determined vs self-determined addition & multiplication
    r1 = (ua + ub) >> 1;          // 8-bit: (15 + 3) >> 1 = 9
    r2 = {4'h0, (ua + ub)};       // 4-bit self-det: 4'h2 -> 8'h02
    r3 = ua * ub;                 // 8-bit: 15 * 3 = 45 = 8'h2d
    r4 = {4'h0, (ua * ub)};       // 4-bit self-det: 45 & 0xF = 4'hD -> 8'h0d

    // Mixed signed/unsigned forces unsigned evaluation (§11.8.1)
    r5 = sa + 4'b0001;            // unsigned: 8 + 1 = 9
    r6 = sa + sb;                 // both signed: -8 + -1 = -9 = 8'hf7
    r7 = (sa + sb) + u8;          // outer + is unsigned -> sa,sb zero-ext: 8 + 15 + 10 = 33 = 8'h21
    r8 = (sa + sb) + s8;          // all signed -> -8 + -1 + -10 = -19 = 8'hed

    // Unary operators context-determined vs self-determined
    r9  = -ua;                    // 8-bit: -15 = 8'hf1
    r10 = {4'h0, -ua};            // 4-bit: -15 = 4'h1 -> 8'h01

    // Assignment LHS signedness does NOT affect RHS signedness (§11.8.2)
    sr1 = sa + 4'b0001;           // RHS unsigned (8 + 1 = 9), stored in signed
    sr2 = sa + sb;                // RHS signed (-9 = 8'hf7)
    sr3 = ~ua;                    // 8-bit: ~8'h0f = 8'hf0
    sr4 = ~sa;                    // 8-bit signed: ~8'hf8 = 8'h07

    // Signed vs unsigned division & modulo
    sd_div = -8'sd7 / 8'sd2;      // -3 = 8'hfd
    sd_mod = -8'sd7 % 8'sd2;      // -1 = 8'hff
    ud_div = -8'sd7 / 8'd2;       // unsigned: 249 / 2 = 124 = 8'h7c
    ud_mod = -8'sd7 % 8'd2;       // unsigned: 249 % 2 = 1 = 8'h01

    // Unbased unsized fill literals ('0, '1)
    fill0 = '0;
    fill1 = '1;

    $display("arith=%h,%h,%h,%h,%h,%h,%h,%h", r1, r2, r3, r4, r5, r6, r7, r8);
    $display("unary=%h,%h,%h,%h,%h,%h", r9, r10, sr1, sr2, sr3, sr4);
    $display("divmod=%h,%h,%h,%h", sd_div, sd_mod, ud_div, ud_mod);
    $display("fill=%b,%b", fill0, fill1);
    $finish;
  end
endmodule
