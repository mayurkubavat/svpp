// =============================================================================
// examples/async_fifo_sva_cov/tb_async_fifo_sva_cov.sv
// Multi-Clock Async FIFO + Concurrent SVA + Functional Coverage (UCIS)
//
// Exercises:
//   - Non-integer asynchronous clock ratio (wr_clk=10ns, rd_clk=14ns)
//   - Concurrent SVA `assert property` & `cover property` across both clock domains
//   - Gray-code single-bit transition invariant (`$countones(wr_gray ^ $past(wr_gray)) <= 1`)
//   - Functional `covergroup` with bins & `cross` exported via `--cov-out`
//   - Golden queue scoreboard checking bit-exact ordering across 64 transactions
// =============================================================================
`timescale 1ns/1ps

module tb_async_fifo_sva_cov;
  localparam int DATA_W = 16;
  localparam int ADDR_W = 3;
  localparam int TOTAL_ITEMS = 64;

  logic              wr_clk = 1'b0;
  logic              rd_clk = 1'b0;
  logic              wr_rst_n = 1'b0;
  logic              rd_rst_n = 1'b0;
  logic              wr_en = 1'b0;
  logic [DATA_W-1:0] wr_data = 16'h0;
  logic              full;
  logic              rd_en = 1'b0;
  logic [DATA_W-1:0] rd_data;
  logic              empty;

  always #5 wr_clk = ~wr_clk; // 100 MHz
  always #7 rd_clk = ~rd_clk; // ~71.4 MHz (non-integer CDC ratio)

  async_fifo #(.DATA_W(DATA_W), .ADDR_W(ADDR_W)) dut (
    .wr_clk   (wr_clk),
    .wr_rst_n (wr_rst_n),
    .wr_en    (wr_en),
    .wr_data  (wr_data),
    .full     (full),
    .rd_clk   (rd_clk),
    .rd_rst_n (rd_rst_n),
    .rd_en    (rd_en),
    .rd_data  (rd_data),
    .empty    (empty)
  );

  // ---- Concurrent SVA Properties (both clock domains) ----
  property p_no_full_and_empty;
    @(posedge wr_clk) disable iff (!wr_rst_n || !rd_rst_n)
      !(full && empty);
  endproperty
  a_no_full_and_empty: assert property (p_no_full_and_empty);

  property p_wr_gray_single_bit;
    @(posedge wr_clk) disable iff (!wr_rst_n)
      ($countones(dut.wr_gray ^ $past(dut.wr_gray)) <= 1);
  endproperty
  a_wr_gray_single_bit: assert property (p_wr_gray_single_bit);

  property p_rd_gray_single_bit;
    @(posedge rd_clk) disable iff (!rd_rst_n)
      ($countones(dut.rd_gray ^ $past(dut.rd_gray)) <= 1);
  endproperty
  a_rd_gray_single_bit: assert property (p_rd_gray_single_bit);

  c_fifo_full:  cover property (@(posedge wr_clk) disable iff (!wr_rst_n) full);
  c_fifo_empty: cover property (@(posedge rd_clk) disable iff (!rd_rst_n) empty);

  // ---- Functional Coverage (FC4SC / UCIS) ----
  covergroup cg_fifo_ops @(posedge wr_clk);
    cp_wr_en: coverpoint wr_en iff (wr_rst_n) {
      bins idle   = {1'b0};
      bins active = {1'b1};
    }
    cp_full: coverpoint full iff (wr_rst_n) {
      bins not_full = {1'b0};
      bins is_full  = {1'b1};
    }
    cp_data_band: coverpoint wr_data[7:0] iff (wr_rst_n && wr_en && !full) {
      bins low  = {[8'h00:8'h3F]};
      bins mid  = {[8'h40:8'h7F]};
      bins high = {[8'h80:8'hFF]};
    }
    cx_wr_full: cross cp_wr_en, cp_full;
  endgroup
  cg_fifo_ops cov_inst = new();

  // ---- Golden Reference Queue Scoreboard ----
  logic [DATA_W-1:0] expected_q[$];
  int wr_count = 0;
  int rd_count = 0;
  int err_count = 0;

  initial begin
    wr_rst_n = 1'b0;
    rd_rst_n = 1'b0;
    #25;
    wr_rst_n = 1'b1;
    rd_rst_n = 1'b1;
  end

  // Writer process: burst to hit FULL, then stream remaining items
  initial begin
    wait (wr_rst_n === 1'b1);
    @(posedge wr_clk);
    while (wr_count < TOTAL_ITEMS) begin
      @(negedge wr_clk);
      if (!full) begin
        automatic logic [DATA_W-1:0] v = {8'(wr_count ^ 8'hA5), 8'((wr_count * 5) & 8'hFF)};
        wr_en   = 1'b1;
        wr_data = v;
        @(posedge wr_clk);
        expected_q.push_back(v);
        wr_count++;
      end else begin
        wr_en = 1'b0;
        @(posedge wr_clk);
      end
    end
    @(negedge wr_clk);
    wr_en = 1'b0;
  end

  // Reader process: delay initial read so FIFO genuinely fills to FULL first, then drain all
  initial begin
    wait (rd_rst_n === 1'b1);
    repeat (10) @(posedge rd_clk); // allow writer to hit full
    while (rd_count < TOTAL_ITEMS) begin
      @(negedge rd_clk);
      if (!empty) begin
        automatic logic [DATA_W-1:0] got = rd_data;
        logic [DATA_W-1:0] exp;
        rd_en = 1'b1;
        @(posedge rd_clk);
        if (expected_q.size() == 0) begin
          $error("ASYNC_FIFO_UNDERFLOW at rd_count=%0d", rd_count);
          err_count++;
        end else begin
          exp = expected_q.pop_front();
          if (got !== exp) begin
            $error("ASYNC_FIFO_MISMATCH idx=%0d got=0x%04h exp=0x%04h", rd_count, got, exp);
            err_count++;
          end
        end
        rd_count++;
      end else begin
        rd_en = 1'b0;
        @(posedge rd_clk);
      end
    end
    @(negedge rd_clk);
    rd_en = 1'b0;
    repeat (4) @(posedge rd_clk);
    if (!empty) begin
      $error("ASYNC_FIFO_NOT_EMPTY_AT_END");
      err_count++;
    end
    if (err_count == 0) begin
      $display("ASYNC_FIFO_SVA_COV_GOLDEN_PASS wr=%0d rd=%0d", wr_count, rd_count);
    end else begin
      $fatal(1, "ASYNC_FIFO_SVA_COV_GOLDEN_FAIL errs=%0d", err_count);
    end
    $finish;
  end
endmodule
