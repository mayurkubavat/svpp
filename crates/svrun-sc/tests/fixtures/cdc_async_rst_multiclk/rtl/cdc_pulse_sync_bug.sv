module cdc_pulse_sync (
    input  logic       clk_a,
    input  logic       clk_b,
    input  logic       rst_n,
    input  logic       pulse_in,
    input  logic [7:0] data_in,
    output logic       pulse_out,
    output logic       toggle_dbg,
    output logic [7:0] data_out
);
    logic       req_toggle_a;
    logic [7:0] data_hold_a;
    logic       sync_b1;
    logic       sync_b2;
    logic       sync_b3;

    always_ff @(posedge clk_a) begin // BUG_ASYNC_RST_MISSING
        if (!rst_n) begin
            req_toggle_a <= 1'b0;
            data_hold_a  <= 8'h00;
        end else if (pulse_in) begin
            req_toggle_a <= ~req_toggle_a;
            data_hold_a  <= data_in;
        end
    end

    assign toggle_dbg = req_toggle_a;

    always_ff @(posedge clk_b or negedge rst_n) begin
        if (!rst_n) begin
            sync_b1   <= 1'b0;
            sync_b2   <= 1'b0;
            sync_b3   <= 1'b0;
            pulse_out <= 1'b0;
            data_out  <= 8'h00;
        end else begin
            sync_b1   <= req_toggle_a;
            sync_b2   <= sync_b1;
            sync_b3   <= sync_b2;
            pulse_out <= (sync_b2 ^ sync_b3);
            if (sync_b2 ^ sync_b3) begin
                data_out <= data_hold_a;
            end
        end
    end
endmodule
