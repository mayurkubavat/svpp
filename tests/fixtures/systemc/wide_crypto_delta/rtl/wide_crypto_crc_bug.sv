module wide_crypto_crc (
    input  logic         clk,
    input  logic         rst_n,
    input  logic         valid_in,
    input  logic [127:0] data_in,
    input  logic [127:0] key_in,
    output logic [127:0] digest_out,
    output logic         delta_ack
);
    logic [127:0] s0;
    logic [127:0] s1;
    logic [127:0] s2;
    logic         d0;
    logic         d1;

    always_comb begin
        s0 = data_in ^ key_in;
        d0 = valid_in;
    end

    always_comb begin
        s1 = {s0[114:0], s0[127:115]} ^ 128'h9E37_79B9_7F4A_7C15_F39C_C060_5CED_C834;
        d1 = d0;
    end

    always_comb begin
        s2[31:0]   = s1[31:0]   ^ 32'hA5A5_5A5A;
        s2[63:32]  = s1[63:32]  ^ s1[95:64];
        s2[95:64]  = s1[95:64]  ^ s1[127:96];
        s2[127:96] = s1[127:96] ^ s1[31:0];
        delta_ack  = d1;
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            digest_out <= 128'h0;
        end else if (delta_ack) begin
            digest_out <= {s2[127:96] ^ 32'h8000_0000, s2[95:0]}; // BUG_WIDE_MSB_FLIP
        end
    end
endmodule
