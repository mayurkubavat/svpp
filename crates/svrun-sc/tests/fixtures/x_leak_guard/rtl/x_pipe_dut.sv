module x_pipe_dut (
    input  logic       clk,
    input  logic       rst_n,
    input  logic       inject_x,
    input  logic [7:0] din,
    output logic [7:0] rtl_bus,
    output logic [7:0] dout,
    output logic       parity
);
    logic [7:0] uninit_reg;

    always_comb begin
        if (inject_x) begin
            rtl_bus = uninit_reg; // X_LEAK_GUARD
        end else begin
            rtl_bus = din;
        end
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            dout   <= 8'd0;
            parity <= 1'b0;
        end else begin
            dout   <= rtl_bus + 8'd1;
            parity <= ^rtl_bus;
        end
    end
endmodule
