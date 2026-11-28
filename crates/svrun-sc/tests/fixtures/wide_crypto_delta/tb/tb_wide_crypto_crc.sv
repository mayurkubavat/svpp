module tb_wide_crypto_crc;
    logic         clk = 1'b0;
    logic         rst_n = 1'b0;
    logic         valid_in = 1'b0;
    logic [127:0] data_in = 128'h0;
    logic [127:0] key_in = 128'h0;
    logic [127:0] digest_out;
    logic         delta_ack;

    always #5 clk = ~clk;

    wide_crypto_crc u_dut (
        .clk        (clk),
        .rst_n      (rst_n),
        .valid_in   (valid_in),
        .data_in    (data_in),
        .key_in     (key_in),
        .digest_out (digest_out),
        .delta_ack  (delta_ack)
    );

    function automatic logic [127:0] calc_digest(
        input logic [127:0] d,
        input logic [127:0] k
    );
        logic [127:0] t0;
        logic [127:0] t1;
        logic [127:0] t2;
        begin
            t0 = d ^ k;
            t1 = {t0[114:0], t0[127:115]} ^ 128'h9E37_79B9_7F4A_7C15_F39C_C060_5CED_C834;
            t2[31:0]   = t1[31:0]   ^ 32'hA5A5_5A5A;
            t2[63:32]  = t1[63:32]  ^ t1[95:64];
            t2[95:64]  = t1[95:64]  ^ t1[127:96];
            t2[127:96] = t1[127:96] ^ t1[31:0];
            return t2;
        end
    endfunction

    integer errors;
    logic [127:0] exp_d;

    initial begin
        errors = 0;
        rst_n  = 1'b0;
        #8;
        if (digest_out !== 128'h0 || delta_ack !== 1'b0) begin
            errors = errors + 1;
            $display("FAIL wide_crypto_crc reset t=%0t", $time);
        end
        rst_n = 1'b1;

        // Vector 1: all 4 u32 words non-zero
        @(negedge clk);
        valid_in = 1'b1;
        data_in  = 128'h1122_3344_5566_7788_99AA_BBCC_DDEE_FF00;
        key_in   = 128'hCAFE_BABE_DEAD_10CC_0123_4567_89AB_CDEF;
        #1;
        if (delta_ack !== 1'b1) begin
            errors = errors + 1;
            $display("FAIL wide_crypto_crc delta_ack t=%0t", $time);
        end
        exp_d = calc_digest(data_in, key_in);
        @(posedge clk);
        #1;
        if (digest_out !== exp_d) begin
            errors = errors + 1;
            $display("FAIL wide_crypto_crc vec1 t=%0t got=%032x exp=%032x", $time, digest_out, exp_d);
        end

        // Vector 2: hold valid_in=0 -> digest_out must retain previous value
        @(negedge clk);
        valid_in = 1'b0;
        data_in  = 128'hFFFF_FFFF_FFFF_FFFF_FFFF_FFFF_FFFF_FFFF;
        @(posedge clk);
        #1;
        if (delta_ack !== 1'b0 || digest_out !== exp_d) begin
            errors = errors + 1;
            $display("FAIL wide_crypto_crc hold t=%0t", $time);
        end

        // Vector 3: 4-state X bit at MSB word [127:96] propagates cleanly
        @(negedge clk);
        valid_in = 1'b1;
        data_in  = {1'bx, 127'h000_0000_0000_0000_0000_0000_0000_0001};
        key_in   = 128'h0;
        exp_d    = calc_digest(data_in, key_in);
        @(posedge clk);
        #1;
        if (digest_out !== exp_d) begin
            errors = errors + 1;
            $display("FAIL wide_crypto_crc vec3 X-prop t=%0t", $time);
        end

        if (errors == 0) begin
            $display("PASS wide_crypto_crc");
        end
        $finish;
    end
endmodule
