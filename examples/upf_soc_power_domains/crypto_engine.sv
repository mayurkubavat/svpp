// =============================================================================
// crypto_engine.sv — Switchable Cipher Engine (Power Domain: PD_CRYPTO)
// Operates on an independent sleep schedule from PD_DSP. Retains `key_reg`
// across power collapse while non-retained `round_state` corrupts to X.
// =============================================================================

module crypto_engine (
  input  logic        clk,
  input  logic        rst_n,
  input  logic        key_load,
  input  logic [15:0] key_in,
  input  logic        msg_valid,
  input  logic [15:0] msg_in,
  output logic [15:0] cipher_out_iso0,
  output logic        cipher_valid_iso0
);
  // UPF-retained key register vs non-retained round state
  logic [15:0] key_reg;
  logic [15:0] round_state;

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      key_reg     <= 16'h0000;
      round_state <= 16'h0000;
    end else begin
      if (key_load) begin
        key_reg <= key_in;
      end
      if (msg_valid) begin
        round_state <= {msg_in[11:0], msg_in[15:12]} ^ key_reg;
      end
    end
  end

  assign cipher_out_iso0   = round_state ^ key_reg;
  assign cipher_valid_iso0 = msg_valid;
endmodule
