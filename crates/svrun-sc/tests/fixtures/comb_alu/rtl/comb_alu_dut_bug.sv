module comb_alu_dut (
    input  logic [31:0] a,
    input  logic [31:0] b,
    input  logic [2:0]  op,
    output logic [31:0] y,
    output logic        zero
);
    always_comb begin
        case (op)
            3'd0: y = a + b;
            3'd1: y = a - b;
            3'd2: y = a & b;
            3'd3: y = a | b;
            3'd4: y = a ^ b ^ 32'h0000_0001; // BUG_COMB_ALU_OP
            3'd5: y = a << b[4:0];
            3'd6: y = a >> b[4:0];
            default: y = 32'd0;
        endcase
        zero = (y == 32'd0);
    end
endmodule
