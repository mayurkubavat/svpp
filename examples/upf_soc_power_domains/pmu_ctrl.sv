// =============================================================================
// pmu_ctrl.sv — Always-On Power Management Unit (PD_AO)
// Sequences isolation, retention save/restore, and power switch control for
// two independent switchable power domains (PD_DSP and PD_CRYPTO).
// =============================================================================

module pmu_ctrl (
  input  logic       clk,
  input  logic       rst_n,
  input  logic       req_dsp_sleep,
  input  logic       req_crypto_sleep,
  input  logic       dsp_pwr_ack,
  input  logic       crypto_pwr_ack,
  output logic [2:0] dsp_fsm,
  output logic [2:0] crypto_fsm,
  output logic       dsp_pwr_en,
  output logic       dsp_iso_en,
  output logic       dsp_ret_save,
  output logic       dsp_ret_restore,
  output logic       crypto_pwr_en,
  output logic       crypto_iso_en,
  output logic       crypto_ret_save,
  output logic       crypto_ret_restore
);
  localparam logic [2:0] ST_ON      = 3'd0;
  localparam logic [2:0] ST_ISO     = 3'd1;
  localparam logic [2:0] ST_SAVE    = 3'd2;
  localparam logic [2:0] ST_OFF     = 3'd3;
  localparam logic [2:0] ST_WAKE    = 3'd4;
  localparam logic [2:0] ST_RESTORE = 3'd5;

  // PD_DSP power-gating sequence FSM
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      dsp_fsm         <= ST_ON;
      dsp_pwr_en      <= 1'b1;
      dsp_iso_en      <= 1'b0;
      dsp_ret_save    <= 1'b0;
      dsp_ret_restore <= 1'b0;
    end else begin
      dsp_ret_save    <= 1'b0;
      dsp_ret_restore <= 1'b0;
      case (dsp_fsm)
        ST_ON: begin
          dsp_pwr_en <= 1'b1;
          dsp_iso_en <= 1'b0;
          if (req_dsp_sleep) begin
            dsp_iso_en <= 1'b1;
            dsp_fsm    <= ST_ISO;
          end
        end
        ST_ISO: begin
          dsp_ret_save <= 1'b1;
          dsp_fsm      <= ST_SAVE;
        end
        ST_SAVE: begin
          dsp_pwr_en <= 1'b0;
          dsp_fsm    <= ST_OFF;
        end
        ST_OFF: begin
          if (!req_dsp_sleep) begin
            dsp_pwr_en <= 1'b1;
            dsp_fsm    <= ST_WAKE;
          end
        end
        ST_WAKE: begin
          if (dsp_pwr_ack) begin
            dsp_ret_restore <= 1'b1;
            dsp_fsm         <= ST_RESTORE;
          end
        end
        ST_RESTORE: begin
          dsp_iso_en <= 1'b0;
          dsp_fsm    <= ST_ON;
        end
        default: begin
          dsp_fsm <= ST_ON;
        end
      endcase
    end
  end

  // PD_CRYPTO independent power-gating sequence FSM
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      crypto_fsm         <= ST_ON;
      crypto_pwr_en      <= 1'b1;
      crypto_iso_en      <= 1'b0;
      crypto_ret_save    <= 1'b0;
      crypto_ret_restore <= 1'b0;
    end else begin
      crypto_ret_save    <= 1'b0;
      crypto_ret_restore <= 1'b0;
      case (crypto_fsm)
        ST_ON: begin
          crypto_pwr_en <= 1'b1;
          crypto_iso_en <= 1'b0;
          if (req_crypto_sleep) begin
            crypto_iso_en <= 1'b1;
            crypto_fsm    <= ST_ISO;
          end
        end
        ST_ISO: begin
          crypto_ret_save <= 1'b1;
          crypto_fsm      <= ST_SAVE;
        end
        ST_SAVE: begin
          crypto_pwr_en <= 1'b0;
          crypto_fsm    <= ST_OFF;
        end
        ST_OFF: begin
          if (!req_crypto_sleep) begin
            crypto_pwr_en <= 1'b1;
            crypto_fsm    <= ST_WAKE;
          end
        end
        ST_WAKE: begin
          if (crypto_pwr_ack) begin
            crypto_ret_restore <= 1'b1;
            crypto_fsm         <= ST_RESTORE;
          end
        end
        ST_RESTORE: begin
          crypto_iso_en <= 1'b0;
          crypto_fsm    <= ST_ON;
        end
        default: begin
          crypto_fsm <= ST_ON;
        end
      endcase
    end
  end
endmodule
