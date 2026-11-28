module tb_comb_alu;
    logic        clk = 1'b0;
    always #5 clk = ~clk;

    logic [31:0] a;
    logic [31:0] b;
    logic [2:0]  op;
    logic [31:0] y;
    logic        zero;

    comb_alu_dut u_dut (
        .a   (a),
        .b   (b),
        .op  (op),
        .y   (y),
        .zero(zero)
    );

    integer errors;

    task automatic check_op(
        input logic [31:0] va,
        input logic [31:0] vb,
        input logic [2:0]  vop,
        input logic [31:0] exp_y,
        input logic        exp_zero
    );
        begin
            @(negedge clk);
            a  = va;
            b  = vb;
            op = vop;
            @(posedge clk);
            if (y !== exp_y || zero !== exp_zero) begin
                errors = errors + 1;
                $display("FAIL op=%0d a=%h b=%h got_y=%h exp_y=%h got_z=%b exp_z=%b",
                         vop, va, vb, y, exp_y, zero, exp_zero);
            end
        end
    endtask

    initial begin
        errors = 0;
        a  = 32'd0;
        b  = 32'd0;
        op = 3'd0;

        check_op(32'd15,          32'd27,          3'd0, 32'd42,          1'b0);
        check_op(32'd10,          32'd10,          3'd1, 32'd0,           1'b1);
        check_op(32'h0000_1234,   32'h0000_00FF,   3'd2, 32'h0000_0034,   1'b0);
        check_op(32'h0000_1200,   32'h0000_0034,   3'd3, 32'h0000_1234,   1'b0);
        check_op(32'h0000_AA55,   32'h0000_0FF0,   3'd4, 32'h0000_A5A5,   1'b0);
        check_op(32'h0000_0001,   32'd36,          3'd5, 32'h0000_0010,   1'b0);
        check_op(32'h8000_0000,   32'd4,           3'd6, 32'h0800_0000,   1'b0);
        check_op(32'd99,          32'd11,          3'd7, 32'd0,           1'b1);

        if (errors == 0) begin
            $display("PASS tb_comb_alu");
        end else begin
            $display("FAIL tb_comb_alu errors=%0d", errors);
        end
        $finish;
    end
endmodule
