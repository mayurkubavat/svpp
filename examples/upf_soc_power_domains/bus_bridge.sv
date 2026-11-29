// =============================================================================
// bus_bridge.sv — Always-On SoC Interconnect Bridge (Power Domain: PD_AO)
// Consumes isolated outputs from PD_DSP and PD_CRYPTO and aggregates status.
// Because every crossing is UPF-isolated before domain shutdown, `bus_rdata`
// remains clean (2-state) across ALL_ON, CRYPTO_SLEEP, DSP_SLEEP, and DEEP_SLEEP.
// =============================================================================

module bus_bridge (
  input  logic        clk,
  input  logic        rst_n,
  input  logic [15:0] dsp_result,
  input  logic        dsp_busy,
  input  logic [15:0] dsp_hold,
  input  logic [15:0] crypto_cipher,
  input  logic        crypto_valid,
  output logic [15:0] bus_rdata,
  output logic [15:0] bus_dsp_shadow,
  output logic [1:0]  bus_flags
);
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      bus_rdata      <= 16'h0000;
      bus_dsp_shadow <= 16'h0000;
      bus_flags      <= 2'b00;
    end else begin
      bus_rdata      <= dsp_result ^ crypto_cipher;
      bus_dsp_shadow <= dsp_hold;
      bus_flags      <= {dsp_busy, crypto_valid};
    end
  end
endmodule
