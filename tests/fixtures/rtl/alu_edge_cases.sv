// Curated Real-RTL Differential Fixture 3:
// Signed/unsigned arithmetic, shifts, part-selects, replications, and 4-state X-propagation ALU.
// diff-oracle: 4state

module alu_edge_cases;
  // 1. Signed vs unsigned arithmetic, comparison, and shift right
  logic signed   [7:0] s_a, s_b, s_res;
  logic unsigned [7:0] u_a, u_b, u_res;
  logic signed  [15:0] s_ext;
  logic unsigned[15:0] u_ext;
  logic signed   [7:0] s_ashr;
  logic          [7:0] u_lshr;

  // 2. Indexed part-selects (+: and -:) and nested replications
  logic [15:0] vec16;
  logic  [3:0] ps_up, ps_dn;
  logic [15:0] rep_val;

  // 3. 4-state X-propagation signals
  logic [7:0] x_a, x_b;
  logic [7:0] x_add, x_sub, x_and, x_or, x_xor;
  logic       x_red_and, x_red_or, x_red_xor;
  logic       x_sel;
  logic [3:0] x_mux_diff, x_mux_same;
  logic       x_land0, x_land1, x_lor0, x_lor1;
  logic       x_ceq, x_cneq, x_eq, x_neq;
  logic [7:0] x_shl, x_shr;

  initial begin
    // --- Signed / Unsigned Arithmetic & Shifts ---
    s_a = -8'sd20;
    s_b = 8'sd7;
    u_a = 8'hEC; // 236 unsigned, -20 signed
    u_b = 8'h07;

    s_res  = s_a + s_b;
    u_res  = u_a + u_b;
    s_ext  = s_a; // sign-extended to 16 bits
    u_ext  = u_a; // zero-extended to 16 bits
    s_ashr = s_a >>> 2; // -20 >>> 2 = -5 (0xFB)
    u_lshr = u_a >>> 2; // unsigned >>> is logical shift: 0xEC >> 2 = 0x3B

    $display("ARITH s_res=%0d(%02h) u_res=%0d(%02h) s_ext=%04h u_ext=%04h",
             s_res, s_res, u_res, u_res, s_ext, u_ext);
    $display("SHIFT s_ashr=%0d(%02h) u_lshr=%02h s_lt=%0d u_lt=%0d",
             s_ashr, s_ashr, u_lshr, (s_a < s_b), (u_a < u_b));

    // Signed division & modulo (IEEE 1800 truncation toward zero)
    $display("DIVMOD s_div=%0d s_mod=%0d u_div=%0d u_mod=%0d",
             (s_a / s_b), (s_a % s_b), (u_a / u_b), (u_a % u_b));

    // Explicit $signed / $unsigned casts
    $display("CAST s_of_u=%0d u_of_s=%0d",
             $signed(u_a) >>> 3, $unsigned(s_a) >> 3);

    // --- Indexed Part-Select & Replication ---
    vec16 = 16'hA5C3;
    for (int idx = 0; idx < 4; idx = idx + 1) begin
      ps_up = vec16[idx * 4 +: 4];
      ps_dn = vec16[(idx * 4 + 3) -: 4];
      $display("PSEL[%0d] up=%0h dn=%0h", idx, ps_up, ps_dn);
    end

    rep_val = {2{2'b10, {3{2'b01}}}};
    $display("REP val=%04h", rep_val);

    // --- 4-State X-Propagation Corner Cases ---
    x_a = 8'b101x_0100;
    x_b = 8'b1100_0x10;
    x_add = x_a + x_b;
    x_sub = x_a - 8'h01;
    x_and = x_a & x_b; // bit 4: x&0=0, bit 2: 1&x=x, bit 0: 0&0=0
    x_or  = x_a | x_b; // bit 4: x|0=x, bit 2: 1|x=1, bit 7: 1|1=1
    x_xor = x_a ^ x_b;
    x_red_and = &x_a; // has 0 bit -> 0
    x_red_or  = |x_a; // has 1 bit -> 1
    x_red_xor = ^x_a; // has x bit -> x

    $display("XALU add=%b sub=%b and=%b or=%b xor=%b", x_add, x_sub, x_and, x_or, x_xor);
    $display("XRED and=%b or=%b xor=%b", x_red_and, x_red_or, x_red_xor);

    // IEEE 1800 §11.4.11 conditional operator with X condition (bit-by-bit merge)
    x_sel      = 1'bx;
    x_mux_diff = x_sel ? 4'b1010 : 4'b1100; // bit3:1==1->1, bit2:0!=1->x, bit1:1!=0->x, bit0:0==0->0 -> 1xx0
    x_mux_same = x_sel ? 4'b0110 : 4'b0110; // all equal -> 0110
    $display("XMUX diff=%b same=%b", x_mux_diff, x_mux_same);

    // Logical AND/OR dominating values with X
    x_land0 = 1'b0 && 1'bx; // 0
    x_land1 = 1'b1 && 1'bx; // x
    x_lor0  = 1'b0 || 1'bx; // x
    x_lor1  = 1'b1 || 1'bx; // 1
    $display("XLOG land=%b,%b lor=%b,%b", x_land0, x_land1, x_lor0, x_lor1);

    // Case equality (=== / !==) vs logical equality (== / !=)
    x_ceq  = (x_a === 8'b101x_0100);
    x_cneq = (x_a !== 8'b1010_0100);
    x_eq   = (x_a ==  8'b101x_0100);
    x_neq  = (x_a !=  8'b1010_0100);
    $display("XEQ ceq=%b cneq=%b eq=%b neq=%b", x_ceq, x_cneq, x_eq, x_neq);

    // Shift by unknown amount produces all X
    x_shl = 8'h5A << x_a[5:4];
    x_shr = 8'h5A >> x_a[5:4];
    $display("XSHF shl=%b shr=%b", x_shl, x_shr);

    $finish;
  end
endmodule
