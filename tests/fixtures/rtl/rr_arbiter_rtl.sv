// Curated Real-RTL Differential Fixture 4:
// Parameterized Multi-Master Round-Robin Arbiter with sticky-grant backpressure.

module rr_arbiter_rtl #(
  parameter int N = 4
) (
  input  logic         clk,
  input  logic         rst_n,
  input  logic [N-1:0] req,
  input  logic         gnt_ready,
  output logic [N-1:0] gnt,
  output logic         gnt_valid,
  output logic [1:0]   gnt_id,
  output logic [1:0]   rr_ptr_obs
);
  logic [N-1:0] mask_q;
  logic [N-1:0] gnt_locked_q;
  logic         lock_q;

  logic [N-1:0] masked_req;
  logic [N-1:0] masked_gnt;
  logic [N-1:0] raw_gnt;
  logic [N-1:0] comb_gnt;

  // Priority-encode lowest set bit (synthesizable isolate-LSB)
  function automatic logic [N-1:0] isolate_lsb(input logic [N-1:0] v);
    logic [N-1:0] out;
    logic         found;
    out   = '0;
    found = 1'b0;
    for (int i = 0; i < N; i = i + 1) begin
      if (v[i] && !found) begin
        out[i] = 1'b1;
        found  = 1'b1;
      end
    end
    return out;
  endfunction

  // Build mask of bits strictly higher than granted bit (next priority start)
  function automatic logic [N-1:0] next_mask(input logic [N-1:0] g);
    logic [N-1:0] m;
    logic         seen;
    m    = '0;
    seen = 1'b0;
    for (int i = 0; i < N; i = i + 1) begin
      m[i] = seen;
      if (g[i]) begin
        seen = 1'b1;
      end
    end
    // Wrap around when MSB was granted: all bits eligible next cycle
    if (m == '0) begin
      m = {N{1'b1}};
    end
    return m;
  endfunction

  always_comb begin
    masked_req = req & mask_q;
    masked_gnt = isolate_lsb(masked_req);
    raw_gnt    = isolate_lsb(req);
    if (lock_q) begin
      comb_gnt = gnt_locked_q;
    end else if (|masked_req) begin
      comb_gnt = masked_gnt;
    end else begin
      comb_gnt = raw_gnt;
    end
  end

  assign gnt       = comb_gnt;
  assign gnt_valid = |comb_gnt;

  always_comb begin
    gnt_id = 2'd0;
    if (comb_gnt[0])      gnt_id = 2'd0;
    else if (comb_gnt[1]) gnt_id = 2'd1;
    else if (comb_gnt[2]) gnt_id = 2'd2;
    else if (comb_gnt[3]) gnt_id = 2'd3;
  end

  always_comb begin
    rr_ptr_obs = 2'd0;
    if (mask_q[0])      rr_ptr_obs = 2'd0;
    else if (mask_q[1]) rr_ptr_obs = 2'd1;
    else if (mask_q[2]) rr_ptr_obs = 2'd2;
    else if (mask_q[3]) rr_ptr_obs = 2'd3;
  end

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      mask_q       <= {N{1'b1}};
      gnt_locked_q <= '0;
      lock_q       <= 1'b0;
    end else begin
      if (gnt_valid && gnt_ready) begin
        // Handshake accepted: rotate priority past granted master & release lock
        mask_q       <= next_mask(comb_gnt);
        lock_q       <= 1'b0;
        gnt_locked_q <= '0;
      end else if (gnt_valid && !gnt_ready) begin
        // Downstream backpressure: hold current grant stable
        lock_q       <= 1'b1;
        gnt_locked_q <= comb_gnt;
      end else begin
        lock_q       <= 1'b0;
        gnt_locked_q <= '0;
      end
    end
  end
endmodule

module rr_arbiter_tb;
  logic       clk = 1'b0;
  logic       rst_n = 1'b0;
  logic [3:0] req = 4'b0000;
  logic       gnt_ready = 1'b1;
  logic [3:0] gnt;
  logic       gnt_valid;
  logic [1:0] gnt_id;
  logic [1:0] rr_ptr;

  always #5 clk = ~clk;

  rr_arbiter_rtl #(.N(4)) dut (
    .clk(clk),
    .rst_n(rst_n),
    .req(req),
    .gnt_ready(gnt_ready),
    .gnt(gnt),
    .gnt_valid(gnt_valid),
    .gnt_id(gnt_id),
    .rr_ptr_obs(rr_ptr)
  );

  int gnt_cnt [0:3];
  int cyc;

  task automatic step_cycle(input logic [3:0] r, input logic rdy);
    @(negedge clk);
    req       = r;
    gnt_ready = rdy;
    #1;
    $display("C%0d req=%b rdy=%b -> v=%b gnt=%b id=%0d ptr=%0d",
             cyc, req, gnt_ready, gnt_valid, gnt, gnt_id, rr_ptr);
    if (gnt_valid && gnt_ready) begin
      gnt_cnt[gnt_id] = gnt_cnt[gnt_id] + 1;
    end
    @(posedge clk);
    cyc = cyc + 1;
  endtask

  initial begin
    for (int i = 0; i < 4; i = i + 1) gnt_cnt[i] = 0;
    cyc = 0;

    #12 rst_n = 1'b1;

    // 1. Full contention fairness (8 cycles -> 2 grants each)
    for (int i = 0; i < 8; i = i + 1) begin
      step_cycle(4'b1111, 1'b1);
    end

    // 2. Sparse requests (masters 1 and 3 only)
    step_cycle(4'b1010, 1'b1);
    step_cycle(4'b1010, 1'b1);
    step_cycle(4'b1010, 1'b1);

    // 3. Backpressure sticky-grant test: master 2 granted, stalled for 2 cycles even while master 0 asserts
    step_cycle(4'b0100, 1'b0);
    step_cycle(4'b0101, 1'b0);
    step_cycle(4'b0101, 1'b1); // accepted -> rotates to master 3/0
    step_cycle(4'b0101, 1'b1); // now master 0 wins

    // 4. Idle cycle + mid-stream reset recovery
    step_cycle(4'b0000, 1'b1);
    @(negedge clk);
    rst_n = 1'b0;
    @(posedge clk);
    @(negedge clk);
    rst_n = 1'b1;
    step_cycle(4'b1111, 1'b1);

    $display("COUNTS m0=%0d m1=%0d m2=%0d m3=%0d",
             gnt_cnt[0], gnt_cnt[1], gnt_cnt[2], gnt_cnt[3]);
    $finish;
  end
endmodule
