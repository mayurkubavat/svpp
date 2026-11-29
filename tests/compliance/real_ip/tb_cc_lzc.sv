// Cycle-accurate differential testbench for PULP common_cells `cc_lzc`.
// Exercises BOTH leading-zero (Width=16, power-of-2) and trailing-zero (Width=13, non-power-of-2)
// instantiations across directed corner cases and 256 LFSR randomized cycles.
module tb_cc_lzc;
  import cc_pkg::*;

  localparam int unsigned WLead = 16;
  localparam int unsigned WTrail = 13;

  logic [WLead-1:0]  lead_in;
  logic [$clog2(WLead)-1:0] lead_cnt;
  logic lead_empty;

  logic [WTrail-1:0] trail_in;
  logic [$clog2(WTrail)-1:0] trail_cnt;
  logic trail_empty;

  cc_lzc #(
    .Width(WLead),
    .Mode(cc_pkg::LZC_LEADING_ZERO_CNT)
  ) u_lzc_lead (
    .in_i(lead_in),
    .cnt_o(lead_cnt),
    .empty_o(lead_empty)
  );

  cc_lzc #(
    .Width(WTrail),
    .Mode(cc_pkg::LZC_TRAILING_ZERO_CNT)
  ) u_lzc_trail (
    .in_i(trail_in),
    .cnt_o(trail_cnt),
    .empty_o(trail_empty)
  );

  logic [31:0] lfsr;
  int cyc;

  task automatic step_and_log(input logic [WLead-1:0] li, input logic [WTrail-1:0] ti);
    begin
      lead_in  = li;
      trail_in = ti;
      #1;
      $display("LZC c=%0d li=%04x lc=%0d le=%0d ti=%04x tc=%0d te=%0d",
               cyc, lead_in, lead_cnt, lead_empty, trail_in, trail_cnt, trail_empty);
      cyc = cyc + 1;
    end
  endtask

  initial begin
    cyc  = 0;
    lfsr = 32'hACE1_1337;

    // Directed: all zeros & all ones
    step_and_log(16'h0000, 13'h0000);
    step_and_log(16'hFFFF, 13'h1FFF);

    // Directed: walking single-1 across every bit
    for (int i = 0; i < 16; i = i + 1) begin
      step_and_log(16'h0001 << i, (i < 13) ? (13'h0001 << i) : 13'h0000);
    end

    // Directed: walking 2-bit pairs & sparse patterns
    for (int i = 0; i < 15; i = i + 1) begin
      step_and_log((16'h0003 << i), (13'h0003 << (i % 12)));
    end

    // 256 LFSR randomized cycles (including sparse masks)
    for (int r = 0; r < 256; r = r + 1) begin
      lfsr = {lfsr[30:0], lfsr[31] ^ lfsr[21] ^ lfsr[1] ^ lfsr[0]};
      if ((r & 7) == 0) begin
        step_and_log(lfsr[15:0] & lfsr[31:16], lfsr[12:0] & lfsr[25:13]);
      end else if ((r & 7) == 1) begin
        step_and_log(lfsr[15:0] >> (r[3:0]), lfsr[12:0] << (r[2:0]));
      end else begin
        step_and_log(lfsr[15:0], lfsr[28:16]);
      end
    end

    $display("LZC_DONE total=%0d", cyc);
    $finish;
  end
endmodule
