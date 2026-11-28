module tb_rr_arbiter;
    logic       clk = 1'b0;
    logic       rst_n = 1'b0;
    logic [3:0] req = 4'b0000;
    logic       lock = 1'b0;
    logic [3:0] gnt;
    logic [1:0] last_ptr;

    always #5 clk = ~clk;

    rr_arbiter u_dut (
        .clk      (clk),
        .rst_n    (rst_n),
        .req      (req),
        .lock     (lock),
        .gnt      (gnt),
        .last_ptr (last_ptr)
    );

    integer errors;
    integer cyc;
    logic [3:0] exp_gnt;
    logic [1:0] exp_ptr;

    task automatic step_check(
        input logic [3:0] nxt_req,
        input logic       nxt_lock,
        input logic [3:0] e_gnt,
        input logic [1:0] e_ptr
    );
        begin
            @(negedge clk);
            req  = nxt_req;
            lock = nxt_lock;
            #1;
            if (gnt !== e_gnt) begin
                errors = errors + 1;
                $display("FAIL rr_arbiter comb t=%0t got gnt=%b exp=%b", $time, gnt, e_gnt);
            end
            @(posedge clk);
            #1;
            if (last_ptr !== e_ptr) begin
                errors = errors + 1;
                $display("FAIL rr_arbiter ptr t=%0t got ptr=%0d exp=%0d", $time, last_ptr, e_ptr);
            end
        end
    endtask

    initial begin
        errors = 0;
        rst_n  = 1'b0;
        req    = 4'b0000;
        lock   = 1'b0;
        #8;
        if (gnt !== 4'b0000 || last_ptr !== 2'd3) begin
            errors = errors + 1;
            $display("FAIL rr_arbiter reset t=%0t gnt=%b ptr=%0d", $time, gnt, last_ptr);
        end
        rst_n = 1'b1;

        // 8 cycles of all 4 masters requesting (rotates 0->1->2->3->0->1->2->3)
        for (cyc = 0; cyc < 8; cyc = cyc + 1) begin
            exp_ptr = cyc[1:0];
            exp_gnt = (4'b0001 << exp_ptr);
            step_check(4'b1111, 1'b0, exp_gnt, exp_ptr);
        end

        // Master 0 granted, then locked for 2 cycles
        step_check(4'b1111, 1'b0, 4'b0001, 2'd0);
        step_check(4'b1111, 1'b1, 4'b0001, 2'd0);
        step_check(4'b1111, 1'b1, 4'b0001, 2'd0);

        // Release lock -> master 1 wins
        step_check(4'b1111, 1'b0, 4'b0010, 2'd1);

        // Sparse requests: req=4'b1010 -> master 3 wins (next after 1 is 2(0), 3(1))
        step_check(4'b1010, 1'b0, 4'b1000, 2'd3);
        // Idle cycle: req=4'b0000 -> gnt=0, ptr stays 3
        step_check(4'b0000, 1'b0, 4'b0000, 2'd3);

        if (errors == 0) begin
            $display("PASS rr_arbiter");
        end
        $finish;
    end
endmodule
