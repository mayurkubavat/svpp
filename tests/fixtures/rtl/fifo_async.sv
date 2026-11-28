// Curated Real-RTL Differential Fixture 1:
// Parameterized Asynchronous Gray-Code FIFO with independent clocks & CDC sync.

module async_fifo #(
  parameter int DATA_W = 8,
  parameter int ADDR_W = 3
) (
  input  logic              wclk,
  input  logic              wrst_n,
  input  logic              winc,
  input  logic [DATA_W-1:0] wdata,
  output logic              wfull,

  input  logic              rclk,
  input  logic              rrst_n,
  input  logic              rinc,
  output logic [DATA_W-1:0] rdata,
  output logic              rempty
);
  localparam int DEPTH = 1 << ADDR_W;

  logic [DATA_W-1:0] mem [0:DEPTH-1];

  logic [ADDR_W:0] wbin, wgray;
  logic [ADDR_W:0] rbin, rgray;
  logic [ADDR_W:0] wq1_rptr, wq2_rptr;
  logic [ADDR_W:0] rq1_wptr, rq2_wptr;

  function automatic logic [ADDR_W:0] bin2gray(input logic [ADDR_W:0] b);
    return (b >> 1) ^ b;
  endfunction

  wire [ADDR_W:0] wbin_next  = wbin + {{ADDR_W{1'b0}}, (winc & ~wfull)};
  wire [ADDR_W:0] wgray_next = bin2gray(wbin_next);
  wire [ADDR_W:0] rbin_next  = rbin + {{ADDR_W{1'b0}}, (rinc & ~rempty)};
  wire [ADDR_W:0] rgray_next = bin2gray(rbin_next);

  wire wfull_val  = (wgray_next == {~wq2_rptr[ADDR_W:ADDR_W-1], wq2_rptr[ADDR_W-2:0]});
  wire rempty_val = (rgray_next == rq2_wptr);

  assign rdata = mem[rbin[ADDR_W-1:0]];

  // Write domain
  always_ff @(posedge wclk or negedge wrst_n) begin
    if (!wrst_n) begin
      wbin     <= '0;
      wgray    <= '0;
      wfull    <= 1'b0;
      wq1_rptr <= '0;
      wq2_rptr <= '0;
    end else begin
      wq1_rptr <= rgray;
      wq2_rptr <= wq1_rptr;
      if (winc && !wfull) begin
        mem[wbin[ADDR_W-1:0]] <= wdata;
      end
      wbin  <= wbin_next;
      wgray <= wgray_next;
      wfull <= wfull_val;
    end
  end

  // Read domain
  always_ff @(posedge rclk or negedge rrst_n) begin
    if (!rrst_n) begin
      rbin     <= '0;
      rgray    <= '0;
      rempty   <= 1'b1;
      rq1_wptr <= '0;
      rq2_wptr <= '0;
    end else begin
      rq1_wptr <= wgray;
      rq2_wptr <= rq1_wptr;
      rbin     <= rbin_next;
      rgray    <= rgray_next;
      rempty   <= rempty_val;
    end
  end
endmodule

module fifo_async_tb;
  localparam int DATA_W = 8;
  localparam int ADDR_W = 3;
  localparam int TOTAL_ITEMS = 20;

  logic              wclk = 1'b0;
  logic              rclk = 1'b0;
  logic              wrst_n = 1'b0;
  logic              rrst_n = 1'b0;
  logic              winc = 1'b0;
  logic [DATA_W-1:0] wdata = 8'h00;
  logic              wfull;
  logic              rinc = 1'b0;
  logic [DATA_W-1:0] rdata;
  logic              rempty;

  // Non-integer clock ratio: wclk period = 10, rclk period = 14
  always #5 wclk = ~wclk;
  always #7 rclk = ~rclk;

  async_fifo #(.DATA_W(DATA_W), .ADDR_W(ADDR_W)) dut (
    .wclk(wclk),
    .wrst_n(wrst_n),
    .winc(winc),
    .wdata(wdata),
    .wfull(wfull),
    .rclk(rclk),
    .rrst_n(rrst_n),
    .rinc(rinc),
    .rdata(rdata),
    .rempty(rempty)
  );

  int wr_count = 0;
  int rd_count = 0;
  int full_stalls = 0;
  int empty_stalls = 0;
  int mismatches = 0;
  logic [15:0] rd_checksum = 16'h0000;

  // Writer process
  initial begin
    #18;
    wrst_n = 1'b1;
    while (wr_count < TOTAL_ITEMS) begin
      @(negedge wclk);
      if (!wfull) begin
        winc  = 1'b1;
        wdata = 8'hA0 + wr_count[7:0] * 8'd3;
        @(posedge wclk);
        #1;
        $display("WR[%0d]=%02h full=%b", wr_count, wdata, wfull);
        wr_count = wr_count + 1;
      end else begin
        winc = 1'b0;
        full_stalls = full_stalls + 1;
        @(posedge wclk);
      end
    end
    @(negedge wclk);
    winc = 1'b0;
  end

  // Reader process (starts slightly later to force initial fill & full backpressure)
  initial begin
    #22;
    rrst_n = 1'b1;
    // Wait a few read clocks to let writer hit full condition
    repeat (6) @(posedge rclk);

    while (rd_count < TOTAL_ITEMS) begin
      @(negedge rclk);
      if (!rempty) begin
        logic [7:0] exp;
        logic [7:0] got;
        exp = 8'hA0 + rd_count[7:0] * 8'd3;
        got = rdata;
        rinc = 1'b1;
        @(posedge rclk);
        #1;
        if (got !== exp) begin
          mismatches = mismatches + 1;
        end
        rd_checksum = rd_checksum + {8'h00, got};
        $display("RD[%0d]=%02h exp=%02h empty=%b", rd_count, got, exp, rempty);
        rd_count = rd_count + 1;
      end else begin
        rinc = 1'b0;
        empty_stalls = empty_stalls + 1;
        @(posedge rclk);
      end
    end
    @(negedge rclk);
    rinc = 1'b0;
    repeat (4) @(posedge rclk);
    $display("SUMMARY wr=%0d rd=%0d full_stalls=%0d empty_stalls=%0d csum=%04h err=%0d rempty=%b wfull=%b",
             wr_count, rd_count, full_stalls, empty_stalls, rd_checksum, mismatches, rempty, wfull);
    $finish;
  end
endmodule
