module tb_x_pipe;
    logic       clk = 1'b0;
    always #5 clk = ~clk;

    logic       rst_n;
    logic       inject_x;
    logic [7:0] din;
    logic [7:0] rtl_bus;
    logic [7:0] dout;
    logic       parity;

    x_pipe_dut u_dut (
        .clk     (clk),
        .rst_n   (rst_n),
        .inject_x(inject_x),
        .din     (din),
        .rtl_bus (rtl_bus),
        .dout    (dout),
        .parity  (parity)
    );

    integer errors;

    initial begin
        errors   = 0;
        rst_n    = 1'b0;
        inject_x = 1'b0;
        din      = 8'd0;

        #2;
        if (dout !== 8'd0 || parity !== 1'b0) begin
            errors = errors + 1;
            $display("FAIL reset dout=%h parity=%b", dout, parity);
        end

        @(negedge clk);
        rst_n = 1'b1;
        din   = 8'h2A;
        @(posedge clk);
        #1;
        if (rtl_bus !== 8'h2A || dout !== 8'h2B || parity !== 1'b1) begin
            errors = errors + 1;
            $display("FAIL cyc1 rtl_bus=%h dout=%h parity=%b", rtl_bus, dout, parity);
        end

        @(negedge clk);
        din = 8'h03;
        @(posedge clk);
        #1;
        if (rtl_bus !== 8'h03 || dout !== 8'h04 || parity !== 1'b0) begin
            errors = errors + 1;
            $display("FAIL cyc2 rtl_bus=%h dout=%h parity=%b", rtl_bus, dout, parity);
        end

        // Trigger X-leakage cycle (inject_x=1 -> rtl_bus & dout become X)
        @(negedge clk);
        inject_x = 1'b1;
        @(posedge clk);
        #1;
        if (rtl_bus !== 8'hXX || dout !== 8'hXX) begin
            errors = errors + 1;
            $display("FAIL expected X propagation rtl_bus=%h dout=%h", rtl_bus, dout);
        end

        // Recover back to clean known state
        @(negedge clk);
        inject_x = 1'b0;
        din      = 8'h10;
        @(posedge clk);
        #1;
        if (rtl_bus !== 8'h10 || dout !== 8'h11 || parity !== 1'b1) begin
            errors = errors + 1;
            $display("FAIL recovery rtl_bus=%h dout=%h parity=%b", rtl_bus, dout, parity);
        end

        if (errors == 0) begin
            $display("PASS tb_x_pipe");
        end else begin
            $display("FAIL tb_x_pipe errors=%0d", errors);
        end
        $finish;
    end
endmodule
