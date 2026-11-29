// Cycle-accurate differential testbench for unmodified full 19-file lowRISC
// Ibex (OpenTitan CPU core) + ibex_register_file_ff.
// Runs a real RV32I arithmetic + load/store program and compares bus outputs
// cycle-for-cycle across sv++ scalar, sv++ parallel, and Verilator.
module tb_ibex_core;
  import ibex_pkg::*;

  logic clk = 1'b0;
  logic rst_n = 1'b0;
  always #5 clk = ~clk;

  logic        instr_req, instr_gnt, instr_rvalid;
  logic [31:0] instr_addr, instr_rdata;
  logic        data_req, data_gnt, data_rvalid, data_we;
  logic [3:0]  data_be;
  logic [31:0] data_addr, data_wdata, data_rdata;
  logic [4:0]  rf_raddr_a, rf_raddr_b, rf_waddr_wb;
  logic        rf_we_wb;
  logic [31:0] rf_wdata_wb, rf_rdata_a, rf_rdata_b;

  // RV32I ROM at boot_addr + 0x80 = 0x00000080:
  //   0x80: addi x1, x0, 42    (0x02a00093) -> x1 = 42
  //   0x84: addi x2, x1, 58    (0x03a08113) -> x2 = 100
  //   0x88: add  x3, x1, x2    (0x002081b3) -> x3 = 142
  //   0x8c: sw   x3, 0x10(x0)  (0x00302823) -> mem[0x10] = 142 (0x8e)
  //   0x90: xor  x4, x3, x1    (0x0011c233) -> x4 = 142 ^ 42 = 164 (0xa4)
  //   0x94: sw   x4, 0x14(x0)  (0x00402a23) -> mem[0x14] = 164 (0xa4)
  //   0x98: jal  x0, 0         (0x0000006f) -> halt loop
  logic [31:0] rom [0:7];
  initial begin
    rom[0] = 32'h02a00093;
    rom[1] = 32'h03a08113;
    rom[2] = 32'h002081b3;
    rom[3] = 32'h00302823;
    rom[4] = 32'h0011c233;
    rom[5] = 32'h00402a23;
    rom[6] = 32'h0000006f;
    rom[7] = 32'h00000013;
  end

  assign instr_gnt = instr_req;
  assign data_gnt  = data_req;

  int unsigned cyc = 0;
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      instr_rvalid <= 1'b0;
      instr_rdata  <= 32'h00000013;
      data_rvalid  <= 1'b0;
      data_rdata   <= 32'h0;
      cyc          <= 0;
    end else begin
      cyc <= cyc + 1;
      instr_rvalid <= instr_req;
      if (instr_req) begin
        instr_rdata <= rom[(instr_addr - 32'h80) >> 2];
      end
      data_rvalid <= data_req;
      if (data_req && data_we) begin
        $display("CYC=%0d STORE addr=%08x wdata=%08x be=%x", cyc, data_addr, data_wdata, data_be);
      end
    end
  end

  /* verilator lint_off PINMISSING */
  ibex_register_file_ff #(
    .RV32E(1'b0),
    .DataWidth(32),
    .DummyInstructions(1'b0),
    .WordZeroVal(32'h0)
  ) u_rf (
    .clk_i(clk),
    .rst_ni(rst_n),
    .test_en_i(1'b0),
    .cheriot_enable_i(IbexMuBiOff),
    .dummy_instr_id_i(1'b0),
    .dummy_instr_wb_i(1'b0),
    .raddr_a_i(rf_raddr_a),
    .rdata_a_o(rf_rdata_a),
    .raddr_b_i(rf_raddr_b),
    .rdata_b_o(rf_rdata_b),
    .waddr_a_i(rf_waddr_wb),
    .wdata_a_i(rf_wdata_wb),
    .wcap_a_i('0),
    .we_a_i(rf_we_wb)
  );

  ibex_core #(
    .PMPEnable(1'b0),
    .ICache(1'b0),
    .BranchTargetALU(1'b0),
    .WritebackStage(1'b0),
    .RV32E(1'b0),
    .RV32M(RV32MFast),
    .RV32B(RV32BNone)
  ) u_dut (
    .clk_i(clk),
    .rst_ni(rst_n),
    .hart_id_i(32'h0),
    .boot_addr_i(32'h0),
    .cheriot_enable_i(IbexMuBiOff),
    .instr_req_o(instr_req),
    .instr_gnt_i(instr_gnt),
    .instr_rvalid_i(instr_rvalid),
    .instr_addr_o(instr_addr),
    .instr_rdata_i(instr_rdata),
    .instr_err_i(1'b0),
    .data_req_o(data_req),
    .data_gnt_i(data_gnt),
    .data_rvalid_i(data_rvalid),
    .data_we_o(data_we),
    .data_be_o(data_be),
    .data_addr_o(data_addr),
    .data_wdata_o(data_wdata),
    .data_rdata_i(data_rdata),
    .data_tag_i(1'b0),
    .data_err_i(1'b0),
    .rf_raddr_a_o(rf_raddr_a),
    .rf_raddr_b_o(rf_raddr_b),
    .rf_waddr_wb_o(rf_waddr_wb),
    .rf_we_wb_o(rf_we_wb),
    .rf_wdata_wb_ecc_o(rf_wdata_wb),
    .rf_rdata_a_ecc_i(rf_rdata_a),
    .rf_rdata_b_ecc_i(rf_rdata_b),
    .rf_rcap_a_ecc_i('0),
    .rf_rcap_b_ecc_i('0),
    .ic_scr_key_valid_i(1'b0),
    .irq_software_i(1'b0),
    .irq_timer_i(1'b0),
    .irq_external_i(1'b0),
    .irq_fast_i(15'b0),
    .irq_nm_i(1'b0),
    .debug_req_i(1'b0),
    .fetch_enable_i(IbexMuBiOn),
    .mcounteren_writable_i(1'b0)
  );
  /* verilator lint_on PINMISSING */

  initial begin
    rst_n = 1'b0;
    #25 rst_n = 1'b1;
    #250;
    $display("DONE pc=%08x", instr_addr);
    $finish;
  end
endmodule
