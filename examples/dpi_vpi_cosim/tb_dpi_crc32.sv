// =============================================================================
// examples/dpi_vpi_cosim/tb_dpi_crc32.sv
// Synthesizable CRC-32 RTL + IEEE 1800 DPI-C Import & Export Golden Example
// =============================================================================
`timescale 1ns/1ps

module crc32_rtl (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        valid_i,
    input  logic [7:0]  data_i,
    output logic [31:0] crc_o
);
  function automatic logic [31:0] crc32_next(logic [31:0] c, logic [7:0] d);
    logic [31:0] tmp;
    tmp = c ^ {24'h0, d};
    for (int i = 0; i < 8; i++) begin
      if (tmp[0])
        tmp = (tmp >> 1) ^ 32'hEDB88320;
      else
        tmp = tmp >> 1;
    end
    return tmp;
  endfunction

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n)
      crc_o <= 32'hFFFF_FFFF;
    else if (valid_i)
      crc_o <= crc32_next(crc_o, data_i);
  end
endmodule

module tb_dpi_crc32;
  import "DPI-C" function int unsigned c_crc32_step(input int unsigned crc_in, input int unsigned byte_val);
  import "DPI-C" context function int c_check_and_notify(input int idx, input int unsigned hw_crc, input int unsigned ref_crc);
  import "DPI-C" function int c_get_callback_count();

  export "DPI-C" function sv_crc_feedback;

  int sv_cb_hits = 0;
  function int sv_crc_feedback(input int byte_idx, input int unsigned hw_crc);
    sv_cb_hits++;
    return (byte_idx >= 0 && hw_crc != 32'h0) ? 1 : 0;
  endfunction

  logic        clk = 1'b0;
  logic        rst_n = 1'b0;
  logic        valid_i = 1'b0;
  logic [7:0]  data_i = 8'h0;
  logic [31:0] crc_o;

  always #5 clk = ~clk;

  crc32_rtl dut (
    .clk     (clk),
    .rst_n   (rst_n),
    .valid_i (valid_i),
    .data_i  (data_i),
    .crc_o   (crc_o)
  );

  initial begin
    automatic int unsigned ref_crc = 32'hFFFF_FFFF;
    automatic int mismatches = 0;

    rst_n = 1'b0;
    repeat (2) @(posedge clk);
    rst_n = 1'b1;

    for (int i = 0; i < 64; i++) begin
      automatic byte b = byte'((i * 37 + 13) & 8'hFF);
      @(negedge clk);
      valid_i = 1'b1;
      data_i  = b;
      ref_crc = c_crc32_step(ref_crc, {24'h0, b});
      @(posedge clk);
      #1;
      if (!c_check_and_notify(i, crc_o, ref_crc)) begin
        $error("DPI_CRC32_MISMATCH idx=%0d hw=0x%08h ref=0x%08h", i, crc_o, ref_crc);
        mismatches++;
      end
    end

    @(negedge clk);
    valid_i = 1'b0;

    if (mismatches == 0 && sv_cb_hits == 64 && c_get_callback_count() == 64) begin
      $display("DPI_CRC32_GOLDEN_PASS bytes=64 final_crc=0x%08h cb=%0d", ~crc_o, sv_cb_hits);
    end else begin
      $fatal(1, "DPI_CRC32_GOLDEN_FAIL mismatches=%0d cb=%0d", mismatches, sv_cb_hits);
    end
    $finish;
  end
endmodule
