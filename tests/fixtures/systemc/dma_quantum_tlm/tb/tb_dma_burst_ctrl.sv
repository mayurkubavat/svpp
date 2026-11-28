module tb_dma_burst_ctrl;
    logic        clk = 1'b0;
    logic        rst_n = 1'b0;
    logic        start = 1'b0;
    logic [31:0] base_addr = 32'd0;
    logic [31:0] len = 32'd0;
    logic        done_irq;
    logic [31:0] beats_done;
    logic [31:0] last_word;

    always #5 clk = ~clk;

    dma_burst_ctrl u_dut (
        .clk        (clk),
        .rst_n      (rst_n),
        .start      (start),
        .base_addr  (base_addr),
        .len        (len),
        .done_irq   (done_irq),
        .beats_done (beats_done),
        .last_word  (last_word)
    );

    integer errors;
    integer wait_cyc;

    initial begin
        errors = 0;
        rst_n  = 1'b0;
        #8;
        if (done_irq !== 1'b0 || beats_done !== 32'd0) begin
            errors = errors + 1;
            $display("FAIL dma_burst_ctrl reset t=%0t", $time);
        end
        rst_n = 1'b1;

        // Burst 1: 4 beats from 0x20 (sampled at t=15, completes at t=55)
        @(negedge clk);
        start     = 1'b1;
        base_addr = 32'h0000_0020;
        len       = 32'd4;
        @(negedge clk);
        start     = 1'b0;

        for (wait_cyc = 0; wait_cyc < 3; wait_cyc = wait_cyc + 1) begin
            @(posedge clk);
            #1;
            if (done_irq !== 1'b0) begin
                errors = errors + 1;
                $display("FAIL dma_burst_ctrl early irq t=%0t beats=%0d", $time, beats_done);
            end
        end

        @(posedge clk);
        #1;
        if (done_irq !== 1'b1 || beats_done !== 32'd4 || last_word !== 32'hA500_002C) begin
            errors = errors + 1;
            $display("FAIL dma_burst_ctrl burst1 t=%0t irq=%b beats=%0d last=0x%08x",
                     $time, done_irq, beats_done, last_word);
        end

        // Burst 2: 2 beats from 0x40
        @(negedge clk);
        start     = 1'b1;
        base_addr = 32'h0000_0040;
        len       = 32'd2;
        @(negedge clk);
        start     = 1'b0;

        @(posedge clk);
        #1;
        if (done_irq !== 1'b0) begin
            errors = errors + 1;
            $display("FAIL dma_burst_ctrl burst2 early irq t=%0t", $time);
        end

        @(posedge clk);
        #1;
        if (done_irq !== 1'b1 || beats_done !== 32'd2 || last_word !== 32'hA500_0044) begin
            errors = errors + 1;
            $display("FAIL dma_burst_ctrl burst2 t=%0t irq=%b beats=%0d last=0x%08x",
                     $time, done_irq, beats_done, last_word);
        end

        if (errors == 0) begin
            $display("PASS dma_burst_ctrl");
        end
        $finish;
    end
endmodule
