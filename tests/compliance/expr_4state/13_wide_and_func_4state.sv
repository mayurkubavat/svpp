// IEEE 1800-2023 §11 / §12.5: Wide (>64-bit) 4-state ops, function casez/casex, continuous assign & local 2-state slice.
module top;
  logic [3:0] ca, cb;
  logic [7:0] cont_sum;
  logic [95:0] wa, wb, wc;

  assign cont_sum = (ca + cb) >> 1;

  function automatic logic [3:0] dec_casez(input logic [3:0] v);
    casez (v)
      4'b1???: dec_casez = 4'h8;
      4'b01??: dec_casez = 4'h4;
      4'b001?: dec_casez = 4'h2;
      default: dec_casez = 4'h0;
    endcase
  endfunction

  function automatic logic [3:0] dec_casex(input logic [3:0] v);
    casex (v)
      4'b1000: dec_casex = 4'hA;
      4'b0100: dec_casex = 4'h5;
      default: dec_casex = 4'h0;
    endcase
  endfunction

  function automatic logic [7:0] test_local_slice(input logic [3:0] x);
    bit [7:0] lb;
    lb = 8'hF0;
    lb[3:0] = x;
    return lb;
  endfunction

  initial begin
    ca = 4'hF;
    cb = 4'h5;
    #1;
    $display("cont=%h", cont_sum);

    // Wide 96-bit 4-state arithmetic, bitwise, shift, equality, and ternary merge
    wa = 96'hFFFF_FFFF_0000_0000_AAAA_5555;
    wb = 96'h0000_0001_FFFF_FFFF_5555_AAAB;
    wc = wa + wb;
    $display("wadd=%h", wc);
    $display("wsh=%h", (wa >> 16));
    $display("wtern=%h", (1'bx ? 96'hAAAA_5555_FFFF_0000_1234_5678
                               : 96'hAAAA_5555_0000_FFFF_1234_5678));

    // Function casez/casex with Z and X in selector
    $display("fcz=%h,%h,%h",
             dec_casez(4'bz000),   // selector Z matches 1??? -> 8
             dec_casez(4'bx100),   // selector X does NOT match 1??? or 01?? -> 0
             dec_casez(4'b01x0));  // pattern ?? masks X -> 4
    $display("fcx=%h,%h",
             dec_casex(4'b1x00),   // selector X matches 1000 -> a
             dec_casex(4'b0z00));  // selector Z matches 0100 -> 5

    // 2-state local slice write maps X/Z -> 0
    $display("lslice=%b", test_local_slice(4'b1x0z));
    $finish;
  end
endmodule
