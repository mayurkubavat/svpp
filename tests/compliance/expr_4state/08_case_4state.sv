// IEEE 1800-2023 §12.5 / §12.5.1: case, casez, casex with 4-state X/Z and context width unification.
module top;
  logic [3:0] sel;

  initial begin
    // Exact 4-state case: X matches X, Z matches Z, X != Z
    sel = 4'b1x0z;
    case (sel)
      4'b1z0z: $display("c1=wrong_z");
      4'b1x0z: $display("c1=exact_xz");
      default: $display("c1=def");
    endcase

    // casez: Z/? is don't-care in BOTH selector AND pattern; X is NOT don't-care!
    casez (4'b1x00)
      4'b1000: $display("cz1=wrong_0");
      4'b1?00: $display("cz1=pat_q");
      default: $display("cz1=def");
    endcase
    casez (4'b1x00)
      4'b1000: $display("cz2=wrong_0");
      4'b1100: $display("cz2=wrong_1");
      default: $display("cz2=def_x_nomatch");
    endcase
    casez (4'b1z00)
      4'b1000: $display("cz3=sel_z_wild");
      default: $display("cz3=def");
    endcase

    // casex: X AND Z/? are don't-care in BOTH selector AND pattern!
    casex (4'b1x00)
      4'b1000: $display("cx1=sel_x_wild");
      default: $display("cx1=def");
    endcase
    casex (4'b1010)
      4'b1x?0: $display("cx2=pat_xz_wild");
      default: $display("cx2=def");
    endcase
    casex (4'b1z00)
      4'b1100: $display("cx3=sel_z_wild");
      default: $display("cx3=def");
    endcase

    // Context width unification across case selector and all items (§12.5)
    case (4'hF + 4'h1)
      8'h10:   $display("cctx=10");
      8'h00:   $display("cctx=00");
      default: $display("cctx=def");
    endcase

    // Signed extension in case comparison when selector & items are all signed
    case (4'sb1111)
      8'sb1111_1111: $display("csgn=match_neg1");
      8'sb0000_1111: $display("csgn=wrong_pos15");
      default:       $display("csgn=def");
    endcase

    $finish;
  end
endmodule
