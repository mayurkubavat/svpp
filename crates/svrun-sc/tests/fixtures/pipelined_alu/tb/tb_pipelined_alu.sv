module tb_pipelined_alu;
    logic               clk = 1'b0;
    logic               rst_n = 1'b0;
    logic               valid_in = 1'b0;
    logic        [2:0]  op = 3'd0;
    logic signed [31:0] a = 32'sd0;
    logic signed [31:0] b = 32'sd0;
    logic               valid_out;
    logic signed [63:0] res;
    logic               ovf;

    always #5 clk = ~clk;

    pipelined_alu u_dut (
        .clk       (clk),
        .rst_n     (rst_n),
        .valid_in  (valid_in),
        .op        (op),
        .a         (a),
        .b         (b),
        .valid_out (valid_out),
        .res       (res),
        .ovf       (ovf)
    );

    integer errors;
    logic               exp_s1_v;
    logic signed [63:0] exp_s1_res;
    logic               exp_s1_ovf;
    logic               exp_s2_v;
    logic signed [63:0] exp_s2_res;
    logic               exp_s2_ovf;

    task automatic apply_and_check(
        input logic               v_in,
        input logic        [2:0]  op_in,
        input logic signed [31:0] a_in,
        input logic signed [31:0] b_in
    );
        logic signed [63:0] a64;
        logic signed [63:0] b64;
        logic signed [63:0] next_res;
        logic               next_ovf;
        logic signed [63:0] sext32;
        begin
            @(negedge clk);
            valid_in = v_in;
            op       = op_in;
            a        = a_in;
            b        = b_in;

            // Advance reference pipeline on posedge, then check settled outputs
            @(posedge clk);
            exp_s2_v   = exp_s1_v;
            exp_s2_res = exp_s1_res;
            exp_s2_ovf = exp_s1_ovf;

            if (v_in) begin
                a64 = {{32{a_in[31]}}, a_in};
                b64 = {{32{b_in[31]}}, b_in};
                next_res = 64'sd0;
                next_ovf = 1'b0;
                case (op_in)
                    3'd0: begin
                        next_res = a64 + b64;
                        next_ovf = (a_in[31] == b_in[31]) && (next_res[31] != a_in[31]);
                    end
                    3'd1: begin
                        next_res = a64 - b64;
                        next_ovf = (a_in[31] != b_in[31]) && (next_res[31] != a_in[31]);
                    end
                    3'd2: begin
                        next_res = a64 * b64;
                        sext32   = {{32{next_res[31]}}, next_res[31:0]};
                        next_ovf = (next_res != sext32);
                    end
                    3'd3: begin
                        next_res = a64 ^ b64;
                        next_ovf = 1'b0;
                    end
                    3'd4: begin
                        next_res = (a64 < b64) ? 64'sd1 : 64'sd0;
                        next_ovf = 1'b0;
                    end
                    default: begin
                        next_res = 64'sd0;
                        next_ovf = 1'b0;
                    end
                endcase
                exp_s1_v   = 1'b1;
                exp_s1_res = next_res;
                exp_s1_ovf = next_ovf;
            end else begin
                exp_s1_v   = 1'b0;
                exp_s1_res = 64'sd0;
                exp_s1_ovf = 1'b0;
            end

            #1;
            if (valid_out !== exp_s2_v || res !== exp_s2_res || ovf !== exp_s2_ovf) begin
                errors = errors + 1;
                $display("FAIL pipelined_alu t=%0t got v=%b res=%0d ovf=%b exp v=%b res=%0d ovf=%b",
                         $time, valid_out, res, ovf, exp_s2_v, exp_s2_res, exp_s2_ovf);
            end
        end
    endtask

    integer idx;
    initial begin
        errors     = 0;
        exp_s1_v   = 1'b0;
        exp_s1_res = 64'sd0;
        exp_s1_ovf = 1'b0;
        exp_s2_v   = 1'b0;
        exp_s2_res = 64'sd0;
        exp_s2_ovf = 1'b0;

        rst_n = 1'b0;
        #12;
        if (valid_out !== 1'b0 || res !== 64'sd0 || ovf !== 1'b0) begin
            errors = errors + 1;
            $display("FAIL pipelined_alu reset t=%0t", $time);
        end
        rst_n = 1'b1;

        // Mixed signed/unsigned & extreme vectors (34 cycles total >= 32 ops)
        apply_and_check(1'b1, 3'd0, 32'sd15, 32'sd27);                   // ADD positive
        apply_and_check(1'b1, 3'd1, 32'sd10, 32'sd25);                   // SUB negative
        apply_and_check(1'b0, 3'd0, 32'sd0, 32'sd0);                     // idle bubble before MUL
        apply_and_check(1'b1, 3'd2, -32'sd2147483648, -32'sd1);          // MUL INT32_MIN * -1
        apply_and_check(1'b1, 3'd2, 32'sd2147483647, 32'sd2147483647);   // MUL INT32_MAX * INT32_MAX
        apply_and_check(1'b1, 3'd0, 32'sd2147483647, 32'sd1);            // ADD overflow
        apply_and_check(1'b1, 3'd1, -32'sd2147483648, 32'sd1);           // SUB overflow
        apply_and_check(1'b1, 3'd3, -32'sd1, 32'sh0F0F_0F0F);            // XOR
        apply_and_check(1'b1, 3'd4, -32'sd100, 32'sd50);                 // SLT true
        apply_and_check(1'b1, 3'd4, 32'sd50, -32'sd100);                 // SLT false

        for (idx = 0; idx < 24; idx = idx + 1) begin
            apply_and_check(
                1'b1,
                idx[2:0] % 3'd5,
                $signed(32'h8000_0000 ^ (idx * 32'h1357_2468)),
                $signed((idx % 2 == 0) ? (idx * 17 - 9) : -(idx * 23 + 5))
            );
        end

        // Drain pipeline
        apply_and_check(1'b0, 3'd0, 32'sd0, 32'sd0);
        apply_and_check(1'b0, 3'd0, 32'sd0, 32'sd0);

        if (errors == 0) begin
            $display("PASS pipelined_alu");
        end
        $finish;
    end
endmodule
