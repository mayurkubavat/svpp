// =============================================================================
// examples/async_fifo_sva_cov/async_fifo.sv
// Dual-Clock Gray-Code Asynchronous FIFO (IEEE 1800-2023 Golden RTL)
// =============================================================================
`timescale 1ns/1ps

module async_fifo #(
    parameter int DATA_W = 16,
    parameter int ADDR_W = 3
) (
    input  logic              wr_clk,
    input  logic              wr_rst_n,
    input  logic              wr_en,
    input  logic [DATA_W-1:0] wr_data,
    output logic              full,

    input  logic              rd_clk,
    input  logic              rd_rst_n,
    input  logic              rd_en,
    output logic [DATA_W-1:0] rd_data,
    output logic              empty
);
  localparam int DEPTH = 1 << ADDR_W;

  logic [DATA_W-1:0] mem [0:DEPTH-1];

  logic [ADDR_W:0] wr_bin, wr_gray, wr_bin_next, wr_gray_next;
  logic [ADDR_W:0] rd_bin, rd_gray, rd_bin_next, rd_gray_next;

  // 2-FF Gray synchronizers across clock domains
  logic [ADDR_W:0] rd_gray_sync1, rd_gray_sync2;
  logic [ADDR_W:0] wr_gray_sync1, wr_gray_sync2;

  assign wr_bin_next  = wr_bin + ((wr_en && !full) ? {{ADDR_W{1'b0}}, 1'b1} : {(ADDR_W+1){1'b0}});
  assign wr_gray_next = (wr_bin_next >> 1) ^ wr_bin_next;

  assign rd_bin_next  = rd_bin + ((rd_en && !empty) ? {{ADDR_W{1'b0}}, 1'b1} : {(ADDR_W+1){1'b0}});
  assign rd_gray_next = (rd_bin_next >> 1) ^ rd_bin_next;

  always_ff @(posedge wr_clk or negedge wr_rst_n) begin
    if (!wr_rst_n) begin
      wr_bin        <= '0;
      wr_gray       <= '0;
      rd_gray_sync1 <= '0;
      rd_gray_sync2 <= '0;
    end else begin
      if (wr_en && !full) begin
        mem[wr_bin[ADDR_W-1:0]] <= wr_data;
      end
      wr_bin        <= wr_bin_next;
      wr_gray       <= wr_gray_next;
      rd_gray_sync1 <= rd_gray;
      rd_gray_sync2 <= rd_gray_sync1;
    end
  end

  assign full = (wr_gray == {~rd_gray_sync2[ADDR_W:ADDR_W-1], rd_gray_sync2[ADDR_W-2:0]});

  always_ff @(posedge rd_clk or negedge rd_rst_n) begin
    if (!rd_rst_n) begin
      rd_bin        <= '0;
      rd_gray       <= '0;
      wr_gray_sync1 <= '0;
      wr_gray_sync2 <= '0;
    end else begin
      rd_bin        <= rd_bin_next;
      rd_gray       <= rd_gray_next;
      wr_gray_sync1 <= wr_gray;
      wr_gray_sync2 <= wr_gray_sync1;
    end
  end

  assign empty   = (rd_gray == wr_gray_sync2);
  assign rd_data = mem[rd_bin[ADDR_W-1:0]];
endmodule
