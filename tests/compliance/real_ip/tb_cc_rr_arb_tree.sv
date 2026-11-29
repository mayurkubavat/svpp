// Cycle-accurate differential testbench for PULP common_cells `cc_rr_arb_tree`.
// Exercises BOTH FairArb=1 (NumIn=8, instantiates 2x `cc_lzc` + binary tree) and
// LockIn=1/FairArb=0 (NumIn=5 non-pow2) across reset, clr, all-req rotation, sparse fairness,
// backpressure lock-in, and 256 LFSR randomized cycles.
module tb_cc_rr_arb_tree;
  import cc_pkg::*;

  logic clk_i;
  logic rst_ni;
  logic clr_i;

  // Instance 1: FairArb=1, NumIn=8, DataWidth=16
  logic [7:0]         f_req_i, f_gnt_o;
  logic [7:0][15:0]   f_data_i;
  logic               f_req_o, f_gnt_i;
  logic [15:0]        f_data_o;
  logic [2:0]         f_idx_o;

  cc_rr_arb_tree #(
    .NumIn(8),
    .DataWidth(16),
    .ExtPrio(1'b0),
    .AxiVldRdy(1'b0),
    .LockIn(1'b0),
    .FairArb(1'b1)
  ) u_arb_fair (
    .clk_i(clk_i),
    .rst_ni(rst_ni),
    .clr_i(clr_i),
    .rr_i(3'd0),
    .req_i(f_req_i),
    .gnt_o(f_gnt_o),
    .data_i(f_data_i),
    .req_o(f_req_o),
    .gnt_i(f_gnt_i),
    .data_o(f_data_o),
    .idx_o(f_idx_o)
  );

  // Instance 2: FairArb=0, LockIn=1, NumIn=5 (non-pow2), DataWidth=16
  logic [4:0]         l_req_i, l_gnt_o;
  logic [4:0][15:0]   l_data_i;
  logic               l_req_o, l_gnt_i;
  logic [15:0]        l_data_o;
  logic [2:0]         l_idx_o;

  cc_rr_arb_tree #(
    .NumIn(5),
    .DataWidth(16),
    .ExtPrio(1'b0),
    .AxiVldRdy(1'b0),
    .LockIn(1'b1),
    .FairArb(1'b0)
  ) u_arb_lock (
    .clk_i(clk_i),
    .rst_ni(rst_ni),
    .clr_i(clr_i),
    .rr_i(3'd0),
    .req_i(l_req_i),
    .gnt_o(l_gnt_o),
    .data_i(l_data_i),
    .req_o(l_req_o),
    .gnt_i(l_gnt_i),
    .data_o(l_data_o),
    .idx_o(l_idx_o)
  );

  logic [31:0] lfsr;
  int cyc;

  task automatic tick(input logic c,
                      input logic [7:0] fr, input logic fg,
                      input logic [4:0] lr, input logic lg,
                      input logic [15:0] seed);
    begin
      clr_i   = c;
      f_req_i = fr;
      f_gnt_i = fg;
      l_req_i = lr;
      l_gnt_i = lg;
      for (int i = 0; i < 8; i = i + 1) begin
        f_data_i[i] = {i[3:0], 12'h000} ^ (seed + i[15:0]);
      end
      for (int j = 0; j < 5; j = j + 1) begin
        l_data_i[j] = {j[3:0], 12'hA00} ^ (seed + j[15:0]);
      end
      #1;
      $display("ARB c=%0d fr=%0d fg=%02x fi=%0d fd=%04x lr=%0d lg=%02x li=%0d ld=%04x",
               cyc, f_req_o, f_gnt_o, f_idx_o, f_data_o, l_req_o, l_gnt_o, l_idx_o, l_data_o);
      clk_i = 1'b1;
      #2;
      clk_i = 1'b0;
      #1;
      cyc = cyc + 1;
    end
  endtask

  initial begin
    clk_i   = 1'b0;
    rst_ni  = 1'b0;
    clr_i   = 1'b0;
    f_req_i = 8'h00;
    f_gnt_i = 1'b0;
    l_req_i = 5'h00;
    l_gnt_i = 1'b0;
    f_data_i = '0;
    l_data_i = '0;
    lfsr    = 32'h1234_9876;
    cyc     = 0;

    #2;
    rst_ni = 1'b1;
    #2;

    // 1. All-request full rotation (10 cycles)
    for (int i = 0; i < 10; i = i + 1) begin
      tick(0, 8'hFF, 1'b1, 5'h1F, 1'b1, 16'h0100 + i[15:0]);
    end

    // 2. Sparse fairness test (only bits 1 and 6 active on fair arb)
    for (int i = 0; i < 8; i = i + 1) begin
      tick(0, 8'b0100_0010, 1'b1, 5'b10100, 1'b1, 16'h0200 + i[15:0]);
    end

    // 3. Backpressure LockIn test: assert reqs with gnt_i=0, then keep reqs while granting
    tick(0, 8'b1010_0100, 1'b0, 5'b10110, 1'b0, 16'h0300);
    tick(0, 8'b1010_0100, 1'b0, 5'b10110, 1'b0, 16'h0301);
    tick(0, 8'b1010_0100, 1'b1, 5'b10110, 1'b1, 16'h0302);

    // 4. Synchronous clear
    tick(1, 8'h00, 1'b0, 5'h00, 1'b0, 16'h0400);

    // 5. 256 LFSR randomized cycles (holding l_req_i stable when LockIn stalls)
    begin
      logic [4:0] prev_lr;
      logic       l_stalled;
      prev_lr   = 5'h00;
      l_stalled = 1'b0;
      for (int r = 0; r < 256; r = r + 1) begin
        logic do_clr;
        logic [4:0] next_lr;
        logic next_lg;
        lfsr   = {lfsr[30:0], lfsr[31] ^ lfsr[21] ^ lfsr[1] ^ lfsr[0]};
        do_clr = (lfsr[31:26] == 6'b111111);
        next_lr = (!do_clr && l_stalled) ? (prev_lr | lfsr[12:8]) : lfsr[12:8];
        next_lg = lfsr[14];
        tick(do_clr, lfsr[7:0], lfsr[13], next_lr, next_lg, lfsr[31:16]);
        l_stalled = (!do_clr) && (|next_lr) && !next_lg;
        prev_lr   = next_lr;
      end
    end

    $display("ARB_DONE total=%0d", cyc);
    $finish;
  end
endmodule
