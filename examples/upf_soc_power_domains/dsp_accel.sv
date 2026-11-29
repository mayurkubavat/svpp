// =============================================================================
// dsp_accel.sv — Switchable DSP MAC Accelerator (Power Domain: PD_DSP)
// Contains non-retained working pipeline registers (corrupted to X on power-off),
// UPF-retained state registers (cfg_gain, acc_retained), and three isolated
// boundary outputs (clamp 0, clamp 1, and latch-hold).
// =============================================================================

module dsp_accel (
  input  logic        clk,
  input  logic        rst_n,
  input  logic        sample_valid,
  input  logic [15:0] sample_in,
  input  logic        cfg_we,
  input  logic [15:0] cfg_wdata,
  output logic [15:0] dsp_result_iso0,
  output logic        dsp_busy_iso1,
  output logic [15:0] dsp_hold_isolatch
);
  // Internal non-retained pipeline registers (corrupt to X when PD_DSP powers off)
  logic [15:0] pipe_stage;
  logic [15:0] acc_work;

  // Internal UPF-retained registers (saved on dsp_ret_save, restored on dsp_ret_restore)
  logic [15:0] cfg_gain;
  logic [15:0] acc_retained;

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      cfg_gain     <= 16'h0001;
      pipe_stage   <= 16'h0000;
      acc_work     <= 16'h0000;
      acc_retained <= 16'h0000;
    end else begin
      if (cfg_we) begin
        cfg_gain <= cfg_wdata;
      end
      if (sample_valid) begin
        pipe_stage   <= sample_in + cfg_gain;
        acc_work     <= acc_work + sample_in;
        acc_retained <= acc_retained + (sample_in ^ cfg_gain);
      end
    end
  end

  assign dsp_result_iso0   = acc_retained;
  assign dsp_busy_iso1     = sample_valid;
  assign dsp_hold_isolatch = cfg_gain;
endmodule
