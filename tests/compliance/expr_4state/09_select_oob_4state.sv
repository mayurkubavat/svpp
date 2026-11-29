// IEEE 1800-2023 §11.5.1 / §11.5.2: Bit-select, part-select, partial OOB, non-zero LSB & array OOB.
module top;
  logic [7:0] v;
  logic [7:4] hi_v;
  logic [0:7] asc_v;
  logic [7:0] arr4 [0:3];
  integer idx;

  // Local variables shadowing module signals with non-zero LSB (`[7:4]`) and ascending (`[0:7]`) bounds.
  function automatic logic [7:0] test_shadow_bounds(input logic [7:0] hi_v, input logic [7:0] asc_v);
    test_shadow_bounds = {hi_v[3:1], hi_v[0], asc_v[3:1], asc_v[0]};
  endfunction

  initial begin
    v     = 8'b1011_0100;
    hi_v  = 4'b1010;
    asc_v = 8'b1100_1010;
    arr4[0] = 8'hAA; arr4[1] = 8'hBB; arr4[2] = 8'hCC; arr4[3] = 8'hDD;

    // Bit-select: in-bounds, negative OOB, high OOB, unknown index -> X
    idx = 0;  $display("b0=%b", v[idx]);
    idx = 7;  $display("b7=%b", v[idx]);
    idx = -1; $display("b_neg=%b", v[idx]);
    idx = 8;  $display("b_hi=%b", v[idx]);
    idx = 32'bx; $display("b_x=%b", v[idx]);
    idx = 32'bz; $display("b_z=%b", v[idx]);

    // Constant part-select: full OOB & partial OOB (X only for out-of-range bits!)
    $display("c_hi_oob=%b", v[9:6]);
    $display("c_lo_oob=%b", v[1:-2]);
    $display("c_all_oob=%b", v[11:8]);

    // Indexed part-select (+: and -:): in-bounds, partial OOB high/low, unknown index
    idx = 4; $display("p_in=%b", v[idx +: 4]);
    idx = 6; $display("p_hi=%b", v[idx +: 4]);
    idx = 1; $display("m_lo=%b", v[idx -: 4]);
    idx = 32'bx; $display("p_x=%b", v[idx +: 4]);

    // Non-zero LSB [7:4] and ascending [0:7] packed vectors + shadowed local bounds
    $display("hi_v=%b,%b,%b,%b", hi_v[7], hi_v[4], hi_v[3], hi_v[6:5]);
    $display("asc_v=%b,%b,%b,%b", asc_v[0], asc_v[7], asc_v[8], asc_v[0:3]);
    $display("shadow=%h", test_shadow_bounds(8'hA5, 8'h3C));

    // Unpacked 4-state array OOB returns all-X (2-state array OOB verified in 12_ieee_strict_4state.sv)
    idx = 4;
    $display("arr_oob=%b", arr4[idx]);
    idx = -1;
    $display("arr_neg=%b", arr4[idx]);
    idx = 32'bx;
    $display("arr_x=%b", arr4[idx]);
    $finish;
  end
endmodule
