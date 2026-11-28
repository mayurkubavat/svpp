// Curated Real-RTL Differential Fixture 2:
// AXI4-Lite 32-bit Register Slave with decoupled AW/W handshakes, WSTRB byte-lanes,
// BREADY/RREADY backpressure, and SLVERR decode on unmapped addresses.

module axi4l_slave #(
  parameter int ADDR_W = 8,
  parameter int DATA_W = 32
) (
  input  logic                aclk,
  input  logic                aresetn,

  // Write address channel
  input  logic [ADDR_W-1:0]   s_awaddr,
  input  logic                s_awvalid,
  output logic                s_awready,

  // Write data channel
  input  logic [DATA_W-1:0]   s_wdata,
  input  logic [DATA_W/8-1:0] s_wstrb,
  input  logic                s_wvalid,
  output logic                s_wready,

  // Write response channel
  output logic [1:0]          s_bresp,
  output logic                s_bvalid,
  input  logic                s_bready,

  // Read address channel
  input  logic [ADDR_W-1:0]   s_araddr,
  input  logic                s_arvalid,
  output logic                s_arready,

  // Read data channel
  output logic [DATA_W-1:0]   s_rdata,
  output logic [1:0]          s_rresp,
  output logic                s_rvalid,
  input  logic                s_rready
);
  localparam logic [1:0] RESP_OKAY   = 2'b00;
  localparam logic [1:0] RESP_SLVERR = 2'b10;

  logic [31:0] regs [0:3];
  logic        aw_seen, w_seen;
  logic [ADDR_W-1:0] aw_latched;
  logic [31:0]       wdata_latched;
  logic [3:0]        wstrb_latched;

  // Accept AW if we haven't latched one and no write response is pending
  assign s_awready = !aw_seen && !s_bvalid;
  // Accept W if we haven't latched one and no write response is pending
  assign s_wready  = !w_seen && !s_bvalid;
  // Accept AR if no read response is pending
  assign s_arready = !s_rvalid;

  function automatic logic [31:0] apply_strb(
    input logic [31:0] cur_val,
    input logic [31:0] new_val,
    input logic [3:0]  strb
  );
    logic [31:0] res;
    res = cur_val;
    if (strb[0]) res[7:0]   = new_val[7:0];
    if (strb[1]) res[15:8]  = new_val[15:8];
    if (strb[2]) res[23:16] = new_val[23:16];
    if (strb[3]) res[31:24] = new_val[31:24];
    return res;
  endfunction

  always_ff @(posedge aclk or negedge aresetn) begin
    if (!aresetn) begin
      regs[0]       <= 32'h0000_0001;
      regs[1]       <= 32'h1234_5678;
      regs[2]       <= 32'h0000_0000;
      regs[3]       <= 32'hCAFE_0000;
      aw_seen       <= 1'b0;
      w_seen        <= 1'b0;
      aw_latched    <= '0;
      wdata_latched <= 32'h0;
      wstrb_latched <= 4'h0;
      s_bvalid      <= 1'b0;
      s_bresp       <= RESP_OKAY;
      s_rvalid      <= 1'b0;
      s_rdata       <= 32'h0;
      s_rresp       <= RESP_OKAY;
    end else begin
      // Write response completion
      if (s_bvalid && s_bready) begin
        s_bvalid <= 1'b0;
      end

      // Capture decoupled AW / W arrivals
      begin
        logic              eff_aw_valid;
        logic              eff_w_valid;
        logic [ADDR_W-1:0] eff_addr;
        logic [31:0]       eff_wdata;
        logic [3:0]        eff_wstrb;

        eff_aw_valid = aw_seen || (s_awvalid && s_awready);
        eff_w_valid  = w_seen  || (s_wvalid  && s_wready);
        eff_addr     = aw_seen ? aw_latched : s_awaddr;
        eff_wdata    = w_seen  ? wdata_latched : s_wdata;
        eff_wstrb    = w_seen  ? wstrb_latched : s_wstrb;

        if (s_awvalid && s_awready) begin
          aw_seen    <= 1'b1;
          aw_latched <= s_awaddr;
        end
        if (s_wvalid && s_wready) begin
          w_seen        <= 1'b1;
          wdata_latched <= s_wdata;
          wstrb_latched <= s_wstrb;
        end

        // Commit write when both AW and W have arrived
        if (eff_aw_valid && eff_w_valid && !s_bvalid) begin
          aw_seen  <= 1'b0;
          w_seen   <= 1'b0;
          s_bvalid <= 1'b1;
          case (eff_addr)
            8'h00: begin
              regs[0] <= apply_strb(regs[0], eff_wdata, eff_wstrb);
              s_bresp <= RESP_OKAY;
            end
            8'h04: begin
              regs[1] <= apply_strb(regs[1], eff_wdata, eff_wstrb);
              s_bresp <= RESP_OKAY;
            end
            8'h08: begin
              regs[2] <= apply_strb(regs[2], eff_wdata, eff_wstrb);
              s_bresp <= RESP_OKAY;
            end
            8'h0C: begin
              regs[3] <= apply_strb(regs[3], eff_wdata, eff_wstrb);
              s_bresp <= RESP_OKAY;
            end
            default: begin
              s_bresp <= RESP_SLVERR;
            end
          endcase
        end
      end

      // Read channel
      if (s_rvalid && s_rready) begin
        s_rvalid <= 1'b0;
      end
      if (s_arvalid && s_arready) begin
        s_rvalid <= 1'b1;
        case (s_araddr)
          8'h00: begin s_rdata <= regs[0]; s_rresp <= RESP_OKAY; end
          8'h04: begin s_rdata <= regs[1]; s_rresp <= RESP_OKAY; end
          8'h08: begin s_rdata <= regs[2]; s_rresp <= RESP_OKAY; end
          8'h0C: begin s_rdata <= regs[3]; s_rresp <= RESP_OKAY; end
          default: begin s_rdata <= 32'hDEAD_BEEF; s_rresp <= RESP_SLVERR; end
        endcase
      end
    end
  end
endmodule

module axi4l_slave_tb;
  logic        aclk = 1'b0;
  logic        aresetn = 1'b0;
  logic [7:0]  awaddr = 8'h0;
  logic        awvalid = 1'b0;
  logic        awready;
  logic [31:0] wdata = 32'h0;
  logic [3:0]  wstrb = 4'h0;
  logic        wvalid = 1'b0;
  logic        wready;
  logic [1:0]  bresp;
  logic        bvalid;
  logic        bready = 1'b0;
  logic [7:0]  araddr = 8'h0;
  logic        arvalid = 1'b0;
  logic        arready;
  logic [31:0] rdata;
  logic [1:0]  rresp;
  logic        rvalid;
  logic        rready = 1'b0;

  always #5 aclk = ~aclk;

  axi4l_slave dut (
    .aclk(aclk),
    .aresetn(aresetn),
    .s_awaddr(awaddr),
    .s_awvalid(awvalid),
    .s_awready(awready),
    .s_wdata(wdata),
    .s_wstrb(wstrb),
    .s_wvalid(wvalid),
    .s_wready(wready),
    .s_bresp(bresp),
    .s_bvalid(bvalid),
    .s_bready(bready),
    .s_araddr(araddr),
    .s_arvalid(arvalid),
    .s_arready(arready),
    .s_rdata(rdata),
    .s_rresp(rresp),
    .s_rvalid(rvalid),
    .s_rready(rready)
  );

  // mode: 0 = simultaneous AW+W, 1 = AW first then W, 2 = W first then AW
  task automatic do_write(
    input logic [7:0]  addr,
    input logic [31:0] data,
    input logic [3:0]  strb,
    input int          mode,
    input int          b_stall_cycles,
    output logic [1:0] resp_out
  );
    @(negedge aclk);
    if (mode == 0) begin
      awaddr  = addr; awvalid = 1'b1;
      wdata   = data; wstrb   = strb; wvalid = 1'b1;
      @(posedge aclk);
      @(negedge aclk);
      awvalid = 1'b0;
      wvalid  = 1'b0;
    end else if (mode == 1) begin
      awaddr  = addr; awvalid = 1'b1;
      @(posedge aclk);
      @(negedge aclk);
      awvalid = 1'b0;
      @(posedge aclk);
      @(negedge aclk);
      wdata = data; wstrb = strb; wvalid = 1'b1;
      @(posedge aclk);
      @(negedge aclk);
      wvalid = 1'b0;
    end else begin
      wdata = data; wstrb = strb; wvalid = 1'b1;
      @(posedge aclk);
      @(negedge aclk);
      wvalid = 1'b0;
      @(posedge aclk);
      @(negedge aclk);
      awaddr = addr; awvalid = 1'b1;
      @(posedge aclk);
      @(negedge aclk);
      awvalid = 1'b0;
    end

    // Optional BREADY backpressure
    bready = 1'b0;
    for (int s = 0; s < b_stall_cycles; s = s + 1) begin
      @(posedge aclk);
    end
    @(negedge aclk);
    bready = 1'b1;
    while (!bvalid) @(posedge aclk);
    resp_out = bresp;
    @(posedge aclk);
    @(negedge aclk);
    bready = 1'b0;
  endtask

  task automatic do_read(
    input  logic [7:0]  addr,
    input  int          r_stall_cycles,
    output logic [31:0] data_out,
    output logic [1:0]  resp_out
  );
    @(negedge aclk);
    araddr  = addr;
    arvalid = 1'b1;
    @(posedge aclk);
    @(negedge aclk);
    arvalid = 1'b0;

    rready = 1'b0;
    for (int s = 0; s < r_stall_cycles; s = s + 1) begin
      @(posedge aclk);
    end
    @(negedge aclk);
    rready = 1'b1;
    while (!rvalid) @(posedge aclk);
    data_out = rdata;
    resp_out = rresp;
    @(posedge aclk);
    @(negedge aclk);
    rready = 1'b0;
  endtask

  logic [31:0] rd_val;
  logic [1:0]  rd_resp, wr_resp;

  initial begin
    #12 aresetn = 1'b1;
    repeat (2) @(posedge aclk);

    // 1. Read reset defaults
    do_read(8'h00, 0, rd_val, rd_resp);
    $display("RD00_RST data=%08h resp=%0d", rd_val, rd_resp);
    do_read(8'h04, 1, rd_val, rd_resp);
    $display("RD04_RST data=%08h resp=%0d", rd_val, rd_resp);

    // 2. Simultaneous AW+W full write to 0x08
    do_write(8'h08, 32'hAABB_CCDD, 4'b1111, 0, 0, wr_resp);
    $display("WR08_FULL resp=%0d", wr_resp);
    do_read(8'h08, 0, rd_val, rd_resp);
    $display("RD08_FULL data=%08h resp=%0d", rd_val, rd_resp);

    // 3. AW-before-W partial WSTRB write (bytes 0 and 2) with BREADY backpressure
    do_write(8'h08, 32'h1122_3344, 4'b0101, 1, 2, wr_resp);
    $display("WR08_STRB resp=%0d", wr_resp);
    do_read(8'h08, 2, rd_val, rd_resp);
    $display("RD08_STRB data=%08h resp=%0d", rd_val, rd_resp);

    // 4. W-before-AW partial WSTRB write (upper half) to 0x0C
    do_write(8'h0C, 32'hBEEF_9999, 4'b1100, 2, 1, wr_resp);
    $display("WR0C_STRB resp=%0d", wr_resp);
    do_read(8'h0C, 0, rd_val, rd_resp);
    $display("RD0C_STRB data=%08h resp=%0d", rd_val, rd_resp);

    // 5. Unmapped address write & read -> SLVERR (2)
    do_write(8'h40, 32'h5555_6666, 4'b1111, 0, 0, wr_resp);
    $display("WR40_ERR  resp=%0d", wr_resp);
    do_read(8'h40, 0, rd_val, rd_resp);
    $display("RD40_ERR  data=%08h resp=%0d", rd_val, rd_resp);

    // 6. Final register bank dump
    for (int idx = 0; idx < 4; idx = idx + 1) begin
      do_read(idx[7:0] << 2, 0, rd_val, rd_resp);
      $display("FINAL[%0d]=%08h resp=%0d", idx, rd_val, rd_resp);
    end
    $finish;
  end
endmodule
