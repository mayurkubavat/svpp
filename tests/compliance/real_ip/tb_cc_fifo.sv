// Cycle-accurate differential testbench for PULP common_cells `cc_fifo`.
// Exercises BOTH standard (FallThrough=0, Depth=8, 32-bit) and fall-through (FallThrough=1,
// Depth=5 non-pow2, 16-bit) FIFOs across reset, fill, drain, simultaneous push+pop, flush, clr,
// and 256 LFSR randomized cycles.
module tb_cc_fifo;
  import cc_pkg::*;

  logic clk_i;
  logic rst_ni;
  logic clr_i;
  logic flush_i;

  // Standard FIFO (Depth=8, 32b, FallThrough=0)
  logic        s_full, s_empty;
  logic [3:0]  s_usage;
  logic [31:0] s_data_i, s_data_o;
  logic        s_push, s_pop;

  // Fall-through FIFO (Depth=5, 16b, FallThrough=1)
  logic        f_full, f_empty;
  logic [2:0]  f_usage;
  logic [15:0] f_data_i, f_data_o;
  logic        f_push, f_pop;

  cc_fifo #(
    .FallThrough(1'b0),
    .DataWidth(32),
    .Depth(8)
  ) u_fifo_std (
    .clk_i(clk_i),
    .rst_ni(rst_ni),
    .clr_i(clr_i),
    .flush_i(flush_i),
    .full_o(s_full),
    .empty_o(s_empty),
    .usage_o(s_usage),
    .data_i(s_data_i),
    .push_i(s_push),
    .data_o(s_data_o),
    .pop_i(s_pop)
  );

  cc_fifo #(
    .FallThrough(1'b1),
    .DataWidth(16),
    .Depth(5)
  ) u_fifo_ft (
    .clk_i(clk_i),
    .rst_ni(rst_ni),
    .clr_i(clr_i),
    .flush_i(flush_i),
    .full_o(f_full),
    .empty_o(f_empty),
    .usage_o(f_usage),
    .data_i(f_data_i),
    .push_i(f_push),
    .data_o(f_data_o),
    .pop_i(f_pop)
  );

  logic [31:0] lfsr;
  int cyc;

  task automatic tick(input logic c, input logic fl,
                      input logic spu, input logic spo, input logic [31:0] sd,
                      input logic fpu, input logic fpo, input logic [15:0] fd);
    begin
      clr_i    = c;
      flush_i  = fl;
      s_push   = spu;
      s_pop    = spo;
      s_data_i = sd;
      f_push   = fpu;
      f_pop    = fpo;
      f_data_i = fd;
      #1;
      // Sample combinational outputs (including FallThrough bypass!) before posedge
      $display("FIFO c=%0d pre sf=%0d se=%0d su=%0d sd=%08x ff=%0d fe=%0d fu=%0d fd=%04x",
               cyc, s_full, s_empty, s_usage, s_data_o, f_full, f_empty, f_usage, f_data_o);
      clk_i = 1'b1;
      #2;
      clk_i = 1'b0;
      #1;
      $display("FIFO c=%0d post sf=%0d se=%0d su=%0d sd=%08x ff=%0d fe=%0d fu=%0d fd=%04x",
               cyc, s_full, s_empty, s_usage, s_data_o, f_full, f_empty, f_usage, f_data_o);
      cyc = cyc + 1;
    end
  endtask

  initial begin
    clk_i    = 1'b0;
    rst_ni   = 1'b0;
    clr_i    = 1'b0;
    flush_i  = 1'b0;
    s_push   = 1'b0;
    s_pop    = 1'b0;
    s_data_i = 32'h0;
    f_push   = 1'b0;
    f_pop    = 1'b0;
    f_data_i = 16'h0;
    lfsr     = 32'hCAFE_BABE;
    cyc      = 0;

    #2;
    rst_ni = 1'b1;
    #2;

    // 1. Directed: FallThrough push+pop when empty (bypass without incrementing pointers)
    tick(0, 0, 1, 0, 32'h1111_0001, 1, 1, 16'hA501);

    // 2. Directed: Fill both FIFOs to full + test push-when-full protection
    for (int i = 0; i < 10; i = i + 1) begin
      tick(0, 0, 1, 0, 32'h2000_0000 + i, 1, 0, 16'hB000 + i[15:0]);
    end

    // 3. Directed: Simultaneous push+pop while full / non-empty
    for (int i = 0; i < 6; i = i + 1) begin
      tick(0, 0, 1, 1, 32'h3000_0000 + i, 1, 1, 16'hC000 + i[15:0]);
    end

    // 4. Directed: Drain completely + pop-when-empty protection
    for (int i = 0; i < 10; i = i + 1) begin
      tick(0, 0, 0, 1, 32'h0, 0, 1, 16'h0);
    end

    // 5. Directed: Push 3, flush_i, push 2, clr_i
    tick(0, 0, 1, 0, 32'h4000_0001, 1, 0, 16'hD001);
    tick(0, 0, 1, 0, 32'h4000_0002, 1, 0, 16'hD002);
    tick(0, 1, 0, 0, 32'h0, 0, 0, 16'h0);
    tick(0, 0, 1, 0, 32'h5000_0001, 1, 0, 16'hE001);
    tick(1, 0, 0, 0, 32'h0, 0, 0, 16'h0);

    // 6. 256 LFSR randomized push/pop/flush/clr cycles (legalized against full/empty)
    for (int r = 0; r < 256; r = r + 1) begin
      logic do_clr, do_flush, spu, spo, fpu, fpo;
      lfsr = {lfsr[30:0], lfsr[31] ^ lfsr[21] ^ lfsr[1] ^ lfsr[0]};
      do_clr   = (lfsr[31:27] == 5'b11111);
      do_flush = (!do_clr) && (lfsr[26:22] == 5'b10101);
      spu = !do_clr && !do_flush && lfsr[0] && !s_full;
      spo = !do_clr && !do_flush && lfsr[1] && !s_empty;
      fpu = !do_clr && !do_flush && lfsr[2] && !f_full;
      fpo = !do_clr && !do_flush && lfsr[3] && (!f_empty || fpu);
      tick(do_clr, do_flush, spu, spo, lfsr ^ 32'h5A5A_1234, fpu, fpo, lfsr[19:4]);
    end

    $display("FIFO_DONE total=%0d", cyc);
    $finish;
  end
endmodule
