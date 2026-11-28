module tb_sig_types;
    logic               clk = 1'b0;
    always #5 clk = ~clk;

    logic               in_bool;
    logic               out_bool;
    logic [0:0]         in_u1;
    logic [0:0]         out_u1;
    logic [31:0]        in_u32;
    logic [31:0]        out_u32;
    logic [63:0]        in_u64;
    logic [63:0]        out_u64;
    logic signed [15:0] in_i16;
    logic signed [15:0] out_i16;
    logic signed [63:0] in_i64;
    logic signed [63:0] out_i64;
    logic [127:0]       in_bv128;
    logic [127:0]       out_bv128;
    logic [71:0]        in_lv72;
    logic [71:0]        out_lv72;
    logic               in_l;
    logic               out_l;

    sig_types_dut u_dut (
        .in_bool  (in_bool),
        .out_bool (out_bool),
        .in_u1    (in_u1),
        .out_u1   (out_u1),
        .in_u32   (in_u32),
        .out_u32  (out_u32),
        .in_u64   (in_u64),
        .out_u64  (out_u64),
        .in_i16   (in_i16),
        .out_i16  (out_i16),
        .in_i64   (in_i64),
        .out_i64  (out_i64),
        .in_bv128 (in_bv128),
        .out_bv128(out_bv128),
        .in_lv72  (in_lv72),
        .out_lv72 (out_lv72),
        .in_l     (in_l),
        .out_l    (out_l)
    );

    integer errors;

    initial begin
        errors = 0;
        in_bool  = 1'b0;
        in_u1    = 1'b0;
        in_u32   = 32'd0;
        in_u64   = 64'd0;
        in_i16   = 16'sd0;
        in_i64   = 64'sd0;
        in_bv128 = 128'd0;
        in_lv72  = 72'd0;
        in_l     = 1'b0;

        @(negedge clk);
        in_bool  = 1'b1;
        in_u1    = 1'b1;
        in_u32   = 32'hFFFF_FFFF;
        in_u64   = 64'h8000_0000_0000_0001;
        in_i16   = -16'sd4;
        in_i64   = -64'sd7;
        in_bv128 = 128'hDDEEFF00_99AABBCC_55667788_11223344;
        in_lv72  = {8'hFF, 32'hCAFE_BABE, 30'd0, 2'bxz};
        in_l     = 1'bx;

        @(posedge clk);
        #1;
        if (out_bool !== 1'b0) begin errors = errors + 1; $display("FAIL out_bool=%b", out_bool); end
        if (out_u1 !== 1'b0) begin errors = errors + 1; $display("FAIL out_u1=%b", out_u1); end
        if (out_u32 !== 32'd0) begin errors = errors + 1; $display("FAIL out_u32=%h", out_u32); end
        if (out_u64 !== (64'h8000_0000_0000_0001 ^ 64'hA5A5_A5A5_5A5A_5A5A)) begin
            errors = errors + 1;
            $display("FAIL out_u64=%h", out_u64);
        end
        if (out_i16 !== -16'sd7) begin errors = errors + 1; $display("FAIL out_i16=%0d", out_i16); end
        if (out_i64 !== 64'sd0) begin errors = errors + 1; $display("FAIL out_i64=%0d", out_i64); end
        if (out_bv128 !== ~128'hDDEEFF00_99AABBCC_55667788_11223344) begin
            errors = errors + 1;
            $display("FAIL out_bv128=%h", out_bv128);
        end
        if (out_lv72 !== {8'hFF, 32'hCAFE_BABE, 30'd0, 2'bxz}) begin
            errors = errors + 1;
            $display("FAIL out_lv72=%h", out_lv72);
        end
        if (out_l !== 1'bx) begin errors = errors + 1; $display("FAIL out_l=%b", out_l); end

        @(negedge clk);
        in_bool  = 1'b0;
        in_u1    = 1'b0;
        in_i16   = 16'sd100;
        in_i64   = 64'sh8000_0000_0000_0000;
        in_lv72  = {8'h0F, 32'h1234_5678, 30'd0, 2'bz1};
        in_l     = 1'bz;

        @(posedge clk);
        #1;
        if (out_bool !== 1'b1) begin errors = errors + 1; $display("FAIL out_bool2=%b", out_bool); end
        if (out_u1 !== 1'b1) begin errors = errors + 1; $display("FAIL out_u1_2=%b", out_u1); end
        if (out_i16 !== 16'sd97) begin errors = errors + 1; $display("FAIL out_i16_2=%0d", out_i16); end
        if (out_i64 !== 64'sh8000_0000_0000_0007) begin
            errors = errors + 1;
            $display("FAIL out_i64_2=%h", out_i64);
        end
        if (out_lv72 !== {8'h0F, 32'h1234_5678, 30'd0, 2'bz1}) begin
            errors = errors + 1;
            $display("FAIL out_lv72_2=%h", out_lv72);
        end
        if (out_l !== 1'bz) begin errors = errors + 1; $display("FAIL out_l2=%b", out_l); end

        if (errors == 0) begin
            $display("PASS tb_sig_types");
        end else begin
            $display("FAIL tb_sig_types errors=%0d", errors);
        end
        $finish;
    end
endmodule
