module pipelined_alu (
    input  logic               clk,
    input  logic               rst_n,
    input  logic               valid_in,
    input  logic        [2:0]  op,
    input  logic signed [31:0] a,
    input  logic signed [31:0] b,
    output logic               valid_out,
    output logic signed [63:0] res,
    output logic               ovf
);
    logic               s1_valid;
    logic        [2:0]  s1_op;
    logic signed [31:0] s1_a;
    logic signed [31:0] s1_b;

    logic               s2_valid;
    logic signed [63:0] s2_res;
    logic               s2_ovf;

    logic signed [63:0] s1_alu_res;
    logic               s1_alu_ovf;

    always_comb begin
        logic signed [63:0] a64;
        logic signed [63:0] b64;
        logic signed [63:0] sext32;
        a64        = {{32{s1_a[31]}}, s1_a};
        b64        = {{32{s1_b[31]}}, s1_b};
        s1_alu_res = 64'sd0;
        s1_alu_ovf = 1'b0;
        sext32     = 64'sd0;

        case (s1_op)
            3'd0: begin
                s1_alu_res = a64 + b64;
                s1_alu_ovf = (s1_a[31] == s1_b[31]) && (s1_alu_res[31] != s1_a[31]);
            end
            3'd1: begin
                s1_alu_res = a64 - b64;
                s1_alu_ovf = (s1_a[31] != s1_b[31]) && (s1_alu_res[31] != s1_a[31]);
            end
            3'd2: begin
                s1_alu_res = a64 * b64;
                sext32     = {{32{s1_alu_res[31]}}, s1_alu_res[31:0]};
                s1_alu_ovf = (s1_alu_res != sext32);
            end
            3'd3: begin
                s1_alu_res = a64 ^ b64;
                s1_alu_ovf = 1'b0;
            end
            3'd4: begin
                s1_alu_res = (a64 < b64) ? 64'sd1 : 64'sd0;
                s1_alu_ovf = 1'b0;
            end
            default: begin
                s1_alu_res = 64'sd0;
                s1_alu_ovf = 1'b0;
            end
        endcase
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            s1_valid <= 1'b0;
            s1_op    <= 3'd0;
            s1_a     <= 32'sd0;
            s1_b     <= 32'sd0;
            s2_valid <= 1'b0;
            s2_res   <= 64'sd0;
            s2_ovf   <= 1'b0;
        end else begin
            if (s1_valid) begin
                s2_valid <= 1'b1;
                s2_res   <= s1_alu_res;
                s2_ovf   <= s1_alu_ovf;
            end else begin
                s2_valid <= 1'b0;
                s2_res   <= 64'sd0;
                s2_ovf   <= 1'b0;
            end

            s1_valid <= valid_in;
            s1_op    <= op;
            s1_a     <= a;
            s1_b     <= b;
        end
    end

    assign valid_out = (s1_valid && (s1_op == 3'd2)) ? 1'b1       : s2_valid; // BUG_PIPE_BYPASS
    assign res       = (s1_valid && (s1_op == 3'd2)) ? s1_alu_res : s2_res;   // BUG_PIPE_BYPASS
    assign ovf       = (s1_valid && (s1_op == 3'd2)) ? s1_alu_ovf : s2_ovf;   // BUG_PIPE_BYPASS
endmodule
