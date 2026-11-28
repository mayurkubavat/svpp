module tb_sync_fifo;
    logic        clk = 1'b0;
    always #5 clk = ~clk;

    logic        rst_n;
    logic        wr_en;
    logic        rd_en;
    logic [31:0] din;
    logic [31:0] dout;
    logic        full;
    logic        empty;
    logic [3:0]  count;

    sync_fifo u_dut (
        .clk  (clk),
        .rst_n(rst_n),
        .wr_en(wr_en),
        .rd_en(rd_en),
        .din  (din),
        .dout (dout),
        .full (full),
        .empty(empty),
        .count(count)
    );

    integer errors;
    integer i;

    initial begin
        errors = 0;
        rst_n  = 1'b0;
        wr_en  = 1'b0;
        rd_en  = 1'b0;
        din    = 32'd0;

        #2;
        if (empty !== 1'b1 || full !== 1'b0 || count !== 4'd0 || dout !== 32'd0) begin
            errors = errors + 1;
            $display("FAIL reset empty=%b full=%b count=%0d dout=%h", empty, full, count, dout);
        end

        @(negedge clk);
        rst_n = 1'b1;

        // Phase 1: Fill 2 and drain 2 so mem[2] remains uninitialized
        for (i = 0; i < 2; i = i + 1) begin
            wr_en = 1'b1;
            rd_en = 1'b0;
            din   = 32'h1000_0000 + i;
            @(posedge clk);
            #1;
            @(negedge clk);
        end
        for (i = 0; i < 2; i = i + 1) begin
            wr_en = 1'b0;
            rd_en = 1'b1;
            @(posedge clk);
            #1;
            if (dout !== (32'h1000_0000 + i)) begin
                errors = errors + 1;
                $display("FAIL phase1 drain i=%0d dout=%h", i, dout);
            end
            @(negedge clk);
        end
        if (empty !== 1'b1 || count !== 4'd0) begin
            errors = errors + 1;
            $display("FAIL phase1 empty=%b count=%0d", empty, count);
        end

        // Attempt empty read: clean FIFO preserves dout=32'h1000_0001; xbug leaks X from uninit mem[2]
        wr_en = 1'b0;
        rd_en = 1'b1;
        @(posedge clk);
        #1;
        if (empty !== 1'b1 || dout !== 32'h1000_0001) begin
            errors = errors + 1;
            $display("FAIL empty_read empty=%b dout=%h", empty, dout);
        end

        // Phase 2: Fill all 8 entries to reach full == 1
        for (i = 0; i < 8; i = i + 1) begin
            @(negedge clk);
            wr_en = 1'b1;
            rd_en = 1'b0;
            din   = 32'hA000_0000 + i;
            @(posedge clk);
            #1;
        end
        if (full !== 1'b1 || empty !== 1'b0 || count !== 4'd8) begin
            errors = errors + 1;
            $display("FAIL full full=%b empty=%b count=%0d", full, empty, count);
        end

        // Attempt overflow write while full
        @(negedge clk);
        wr_en = 1'b1;
        rd_en = 1'b0;
        din   = 32'hDEAD_BEEF;
        @(posedge clk);
        #1;
        if (full !== 1'b1 || count !== 4'd8) begin
            errors = errors + 1;
            $display("FAIL overflow full=%b count=%0d", full, count);
        end

        // Pop 4 entries
        for (i = 0; i < 4; i = i + 1) begin
            @(negedge clk);
            wr_en = 1'b0;
            rd_en = 1'b1;
            @(posedge clk);
            #1;
            if (dout !== (32'hA000_0000 + i)) begin
                errors = errors + 1;
                $display("FAIL pop i=%0d dout=%h", i, dout);
            end
        end

        // Simultaneous R/W for 4 cycles
        for (i = 0; i < 4; i = i + 1) begin
            @(negedge clk);
            wr_en = 1'b1;
            rd_en = 1'b1;
            din   = 32'hB000_0000 + i;
            @(posedge clk);
            #1;
            if (dout !== (32'hA000_0004 + i) || count !== 4'd4) begin
                errors = errors + 1;
                $display("FAIL sim_rw i=%0d dout=%h count=%0d", i, dout, count);
            end
        end

        // Drain remaining 4 entries to empty == 1
        for (i = 0; i < 4; i = i + 1) begin
            @(negedge clk);
            wr_en = 1'b0;
            rd_en = 1'b1;
            @(posedge clk);
            #1;
            if (dout !== (32'hB000_0000 + i)) begin
                errors = errors + 1;
                $display("FAIL drain i=%0d dout=%h", i, dout);
            end
        end
        if (empty !== 1'b1 || full !== 1'b0 || count !== 4'd0) begin
            errors = errors + 1;
            $display("FAIL empty empty=%b full=%b count=%0d", empty, full, count);
        end

        if (errors == 0) begin
            $display("PASS tb_sync_fifo");
        end else begin
            $display("FAIL tb_sync_fifo errors=%0d", errors);
        end
        $finish;
    end
endmodule
