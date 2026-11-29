// oracle-skip: iverilog (iverilog lacks 'inside', returns z instead of IEEE Table 11-20 x on z/z ternary, and returns x on 2-state array OOB)
// oracle-note: insim (insim returns 0 instead of IEEE §11.4.13 x on '4'b1x10 inside {4'b1010}' and x on arr2[32'bx])
// Strict IEEE 1800-2023 4-state self-checking fixture for Table 11-20, §11.4.13, §12.5.4, and §7.4.6 Table 7-1.
module top;
  localparam logic [63:0] LP_U64POW_NEG = 64'hFFFF_FFFF_FFFF_FFFF ** -32'sd1;
  logic [3:0] x;
  logic [3:0] tz;
  logic r1, r2, r3, r4, r5, r6;
  logic [7:0] arr4 [0:3];
  bit   [7:0] arr2 [0:3];
  integer idx;

  initial begin
    // 1. Strict IEEE 1800-2023 §11.4.11 Table 11-20: ambiguous ternary with Z/Z produces X (not Z!)
    tz = 1'bx ? 4'b01zz : 4'b01zz;
    $display("tern_zz=%b", tz);
    if (tz !== 4'b01xx) $display("FAIL tern_zz=%b expected 01xx", tz);

    // 2. Strict IEEE 1800-2023 §11.4.13 `inside` with LHS X/Z
    x = 4'b1010;
    r1 = (x inside {4'b1?1?, [4'd0:4'd3]});
    r2 = (x inside {[4'd8:4'd12]});
    r3 = (x inside {4'b0000, [4'd1:4'd5]});
    x = 4'b1x10;
    r4 = (x inside {4'b1?10});   // LHS X masked by RHS ? -> 1'b1
    r5 = (x inside {4'b1010});   // LHS X unmasked -> 1'bx
    r6 = (x inside {4'b0000});   // known MSB mismatch -> 1'b0
    $display("inside=%b,%b,%b,%b,%b,%b", r1, r2, r3, r4, r5, r6);
    if (r1 !== 1'b1 || r2 !== 1'b1 || r3 !== 1'b0 ||
        r4 !== 1'b1 || r5 !== 1'bx || r6 !== 1'b0) begin
      $display("FAIL inside=%b,%b,%b,%b,%b,%b", r1, r2, r3, r4, r5, r6);
    end

    // 3. Strict IEEE 1800-2023 §12.5.4 `case (...) inside` with X in selector
    case (4'b1x10) inside
      4'b1010: $display("FAIL ci2 matched x against 0");
      4'b1?10: $display("ci2=wild");
      default: $display("FAIL ci2 fell through");
    endcase

    case (4'b1x10) inside
      4'b1010: $display("FAIL ci3 matched x against 0");
      default: $display("ci3=def_x_nomatch");
    endcase

    // 4. Strict IEEE 1800-2023 §7.4.6 Table 7-1: OOB read of 4-state array -> 'x, 2-state array -> '0
    arr4[0] = 8'hAA; arr4[1] = 8'hBB; arr4[2] = 8'hCC; arr4[3] = 8'hDD;
    arr2[0] = 8'h11; arr2[1] = 8'h22; arr2[2] = 8'h33; arr2[3] = 8'h44;
    idx = 4;
    if (arr4[idx] !== 8'bxxxx_xxxx || arr2[idx] !== 8'h00)
      $display("FAIL oob_hi %b %b", arr4[idx], arr2[idx]);
    idx = -1;
    if (arr4[idx] !== 8'bxxxx_xxxx || arr2[idx] !== 8'h00)
      $display("FAIL oob_neg %b %b", arr4[idx], arr2[idx]);
    idx = 32'bx;
    if (arr4[idx] !== 8'bxxxx_xxxx || arr2[idx] !== 8'h00)
      $display("FAIL oob_x %b %b", arr4[idx], arr2[idx]);
    $display("arr_oob_ieee=PASS");

    // 5. Strict IEEE 1800-2023 Table 11-4: 64-bit unsigned max base with negative exponent -> 0
    if ((64'hFFFF_FFFF_FFFF_FFFF ** -32'sd1) !== 64'h0 || LP_U64POW_NEG !== 64'h0)
      $display("FAIL u64_negpow");
    $display("u64_negpow=PASS");
    $finish;
  end
endmodule
