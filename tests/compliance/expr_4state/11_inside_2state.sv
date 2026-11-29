// oracle: verilator
// oracle-skip: iverilog (iverilog -g2012 does not support 'inside' or 'case inside')
// IEEE 1800-2023 §11.4.13 / §12.5.4: `inside` & `case (...) inside` cross-checked against Verilator & insim.
module top;
  logic [3:0] x;

  initial begin
    x = 4'b1010;
    $display("in=%b,%b,%b,%b",
             (x inside {4'b1?1?, [4'd0:4'd3]}),
             (x inside {[4'd8:4'd12]}),
             (x inside {4'b0000, [4'd1:4'd5]}),
             (x inside {4'd10}));

    case (x) inside
      [4'd0:4'd7]:  $display("ci1=lo");
      [4'd8:4'd12]: $display("ci1=mid");
      default:      $display("ci1=def");
    endcase

    case (4'b1010) inside
      4'b0???: $display("ci2=lo");
      4'b1?10: $display("ci2=wild");
      default: $display("ci2=def");
    endcase

    case (4'd15) inside
      [4'd0:4'd7], 4'd12: $display("ci3=hit");
      default:            $display("ci3=def");
    endcase

    $finish;
  end
endmodule
