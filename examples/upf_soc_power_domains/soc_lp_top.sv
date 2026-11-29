// =============================================================================
// soc_lp_top.sv — Multi-Module Multi-Domain UPF 3.1 SoC Power-Management Demo
// Instantiates:
//   - u_pmu    (PD_AO)     : Sequenced PMU controller for PD_DSP & PD_CRYPTO
//   - u_dsp    (PD_DSP)    : Switchable 16-bit MAC with retention & 3 iso modes
//   - u_crypto (PD_CRYPTO) : Independent switchable cipher with retained key
//   - u_bridge (PD_AO)     : Always-on bus bridge verifying clean iso crossings
//
// Run with SV++:
//   sv++ --upf soc_lp.upf --lp-lint error --lp-ucis soc_lp_pst.xml \
//        --fst soc_lp.fst pmu_ctrl.sv dsp_accel.sv crypto_engine.sv \
//        bus_bridge.sv soc_lp_top.sv
// =============================================================================

`timescale 1ns/1ns

module soc_lp_top;
  logic        clk = 1'b0;
  logic        rst_n = 1'b0;

  // PMU requests & switch acks
  logic        req_dsp_sleep = 1'b0;
  logic        req_crypto_sleep = 1'b0;
  logic        dsp_pwr_ack = 1'b1;
  logic        crypto_pwr_ack = 1'b1;

  // PMU power/isolation/retention control wires
  logic [2:0]  dsp_fsm, crypto_fsm;
  logic        dsp_pwr_en, dsp_iso_en, dsp_ret_save, dsp_ret_restore;
  logic        crypto_pwr_en, crypto_iso_en, crypto_ret_save, crypto_ret_restore;

  // DSP stimulus & isolated boundary outputs
  logic        sample_valid = 1'b0;
  logic [15:0] sample_in = 16'h0000;
  logic        cfg_we = 1'b0;
  logic [15:0] cfg_wdata = 16'h0000;
  logic [15:0] dsp_result_iso0, dsp_hold_isolatch;
  logic        dsp_busy_iso1;

  // Crypto stimulus & isolated boundary outputs
  logic        key_load = 1'b0;
  logic [15:0] key_in = 16'h0000;
  logic        msg_valid = 1'b0;
  logic [15:0] msg_in = 16'h0000;
  logic [15:0] cipher_out_iso0;
  logic        cipher_valid_iso0;

  // Always-on bus bridge outputs
  logic [15:0] bus_rdata, bus_dsp_shadow;
  logic [1:0]  bus_flags;

  pmu_ctrl u_pmu (
    .clk(clk),
    .rst_n(rst_n),
    .req_dsp_sleep(req_dsp_sleep),
    .req_crypto_sleep(req_crypto_sleep),
    .dsp_pwr_ack(dsp_pwr_ack),
    .crypto_pwr_ack(crypto_pwr_ack),
    .dsp_fsm(dsp_fsm),
    .crypto_fsm(crypto_fsm),
    .dsp_pwr_en(dsp_pwr_en),
    .dsp_iso_en(dsp_iso_en),
    .dsp_ret_save(dsp_ret_save),
    .dsp_ret_restore(dsp_ret_restore),
    .crypto_pwr_en(crypto_pwr_en),
    .crypto_iso_en(crypto_iso_en),
    .crypto_ret_save(crypto_ret_save),
    .crypto_ret_restore(crypto_ret_restore)
  );

  dsp_accel u_dsp (
    .clk(clk),
    .rst_n(rst_n),
    .sample_valid(sample_valid),
    .sample_in(sample_in),
    .cfg_we(cfg_we),
    .cfg_wdata(cfg_wdata),
    .dsp_result_iso0(dsp_result_iso0),
    .dsp_busy_iso1(dsp_busy_iso1),
    .dsp_hold_isolatch(dsp_hold_isolatch)
  );

  crypto_engine u_crypto (
    .clk(clk),
    .rst_n(rst_n),
    .key_load(key_load),
    .key_in(key_in),
    .msg_valid(msg_valid),
    .msg_in(msg_in),
    .cipher_out_iso0(cipher_out_iso0),
    .cipher_valid_iso0(cipher_valid_iso0)
  );

  bus_bridge u_bridge (
    .clk(clk),
    .rst_n(rst_n),
    .dsp_result(dsp_result_iso0),
    .dsp_busy(dsp_busy_iso1),
    .dsp_hold(dsp_hold_isolatch),
    .crypto_cipher(cipher_out_iso0),
    .crypto_valid(cipher_valid_iso0),
    .bus_rdata(bus_rdata),
    .bus_dsp_shadow(bus_dsp_shadow),
    .bus_flags(bus_flags)
  );

  always #5 clk = ~clk;

  initial begin
    // Phase 1 (t=0..50ns): Boot & Active Compute in BOTH PD_DSP and PD_CRYPTO (PST: ALL_ON)
    #12 rst_n = 1'b1;

    // Load DSP gain=0x0055 and Crypto key=0xCAFE
    @(negedge clk);
    cfg_we    = 1'b1;
    cfg_wdata = 16'h0055;
    key_load  = 1'b1;
    key_in    = 16'hCAFE;
    @(negedge clk);
    cfg_we    = 1'b0;
    key_load  = 1'b0;

    // Stream 3 active samples through DSP & Crypto
    sample_valid = 1'b1;
    sample_in    = 16'h0100;
    msg_valid    = 1'b1;
    msg_in       = 16'h1234;
    @(negedge clk);
    sample_in    = 16'h0200;
    msg_in       = 16'h5678;
    @(negedge clk);
    sample_in    = 16'h0300;
    msg_valid    = 1'b0;
    @(negedge clk);
    $display("[t=%0t] PHASE1_ALL_ON: dsp_iso0=%h dsp_latch=%h cipher_iso0=%h bus=%h",
             $time, dsp_result_iso0, dsp_hold_isolatch, cipher_out_iso0, bus_rdata);

    // Phase 2 (t=60..110ns): Put PD_CRYPTO to sleep while PD_DSP stays ACTIVE (PST: CRYPTO_SLEEP)
    req_crypto_sleep = 1'b1;
    sample_in        = 16'h0400;
    @(negedge clk);
    sample_in        = 16'h0500;
    @(negedge clk);
    sample_in        = 16'h0600;
    @(negedge clk);
    @(negedge clk);
    $display("[t=%0t] PHASE2_CRYPTO_SLEEP: crypto_ack=%b cipher_iso0=%h dsp_iso0=%h bus=%h",
             $time, crypto_pwr_ack, cipher_out_iso0, dsp_result_iso0, bus_rdata);

    // Phase 3 (t=110..160ns): Put PD_DSP to sleep too -> DEEP_SLEEP (both domains OFF!)
    sample_valid  = 1'b0;
    req_dsp_sleep = 1'b1;
    repeat (5) @(negedge clk);
    $display("[t=%0t] PHASE3_DEEP_SLEEP: dsp_ack=%b iso0=%h iso1=%b latch=%h bus=%h",
             $time, dsp_pwr_ack, dsp_result_iso0, dsp_busy_iso1, dsp_hold_isolatch, bus_rdata);

    // Phase 4 (t=160..210ns): Wake PD_DSP first (PST: CRYPTO_SLEEP again) -> restore cfg_gain & acc_retained!
    req_dsp_sleep = 1'b0;
    repeat (4) @(negedge clk);
    $display("[t=%0t] PHASE4_DSP_RESTORED: dsp_ack=%b dsp_iso0=%h dsp_latch=%h bus=%h",
             $time, dsp_pwr_ack, dsp_result_iso0, dsp_hold_isolatch, bus_rdata);

    // Phase 5 (t=210..260ns): Wake PD_CRYPTO (PST: ALL_ON) & resume compute using restored key_reg + cfg_gain!
    req_crypto_sleep = 1'b0;
    repeat (4) @(negedge clk);
    $display("[t=%0t] PHASE5_CRYPTO_RESTORED: crypto_ack=%b cipher_iso0=%h",
             $time, crypto_pwr_ack, cipher_out_iso0);

    sample_valid = 1'b1;
    sample_in    = 16'h0010;
    msg_valid    = 1'b1;
    msg_in       = 16'hABCD;
    @(negedge clk);
    sample_in    = 16'h0020;
    msg_in       = 16'hBEEF;
    @(negedge clk);
    sample_valid = 1'b0;
    msg_valid    = 1'b0;
    @(negedge clk);
    $display("[t=%0t] PHASE6_RESUMED: dsp_iso0=%h dsp_latch=%h cipher_iso0=%h bus=%h",
             $time, dsp_result_iso0, dsp_hold_isolatch, cipher_out_iso0, bus_rdata);

    // Phase 7 (t=260..320ns): Put ONLY PD_DSP to sleep while PD_CRYPTO stays ACTIVE (PST: DSP_SLEEP -> 100% PST coverage!)
    req_dsp_sleep = 1'b1;
    msg_valid     = 1'b1;
    msg_in        = 16'h4321;
    repeat (4) @(negedge clk);
    $display("[t=%0t] PHASE7_DSP_SLEEP: dsp_ack=%b crypto_ack=%b dsp_iso0=%h cipher_iso0=%h",
             $time, dsp_pwr_ack, crypto_pwr_ack, dsp_result_iso0, cipher_out_iso0);
    req_dsp_sleep = 1'b0;
    msg_valid     = 1'b0;
    repeat (4) @(negedge clk);
    $display("[t=%0t] PHASE8_FINAL_ALL_ON: dsp_ack=%b dsp_iso0=%h dsp_latch=%h",
             $time, dsp_pwr_ack, dsp_result_iso0, dsp_hold_isolatch);

    $finish;
  end
endmodule
