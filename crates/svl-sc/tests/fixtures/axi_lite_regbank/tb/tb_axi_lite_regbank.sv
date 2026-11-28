module tb_axi_lite_regbank;
    logic        clk = 1'b0;
    always #5 clk = ~clk;

    logic        rst_n;
    logic        awvalid;
    logic        awready;
    logic [31:0] awaddr;
    logic        wvalid;
    logic        wready;
    logic [31:0] wdata;
    logic [3:0]  wstrb;
    logic        bvalid;
    logic        bready;
    logic [1:0]  bresp;
    logic        arvalid;
    logic        arready;
    logic [31:0] araddr;
    logic        rvalid;
    logic        rready;
    logic [31:0] rdata;
    logic [1:0]  rresp;

    axi_lite_regbank u_dut (
        .clk    (clk),
        .rst_n  (rst_n),
        .awvalid(awvalid),
        .awready(awready),
        .awaddr (awaddr),
        .wvalid (wvalid),
        .wready (wready),
        .wdata  (wdata),
        .wstrb  (wstrb),
        .bvalid (bvalid),
        .bready (bready),
        .bresp  (bresp),
        .arvalid(arvalid),
        .arready(arready),
        .araddr (araddr),
        .rvalid (rvalid),
        .rready (rready),
        .rdata  (rdata),
        .rresp  (rresp)
    );

    integer errors;

    task automatic axil_write(
        input logic [31:0] addr,
        input logic [31:0] data,
        input logic [3:0]  strb,
        input logic [1:0]  exp_resp
    );
        begin
            @(negedge clk);
            awvalid = 1'b1;
            wvalid  = 1'b1;
            awaddr  = addr;
            wdata   = data;
            wstrb   = strb;
            @(posedge clk);
            #1;
            if (bvalid !== 1'b1 || bresp !== exp_resp) begin
                errors = errors + 1;
                $display("FAIL write addr=%h bvalid=%b bresp=%b exp=%b", addr, bvalid, bresp, exp_resp);
            end
            @(negedge clk);
            awvalid = 1'b0;
            wvalid  = 1'b0;
            @(posedge clk);
        end
    endtask

    task automatic axil_read(
        input logic [31:0] addr,
        input logic [31:0] exp_data,
        input logic [1:0]  exp_resp
    );
        begin
            @(negedge clk);
            arvalid = 1'b1;
            araddr  = addr;
            @(posedge clk);
            #1;
            if (rvalid !== 1'b1 || rresp !== exp_resp || rdata !== exp_data) begin
                errors = errors + 1;
                $display("FAIL read addr=%h rvalid=%b rresp=%b rdata=%h exp_data=%h exp_resp=%b",
                         addr, rvalid, rresp, rdata, exp_data, exp_resp);
            end
            @(negedge clk);
            arvalid = 1'b0;
            @(posedge clk);
        end
    endtask

    initial begin
        errors  = 0;
        rst_n   = 1'b0;
        awvalid = 1'b0;
        awaddr  = 32'd0;
        wvalid  = 1'b0;
        wdata   = 32'd0;
        wstrb   = 4'd0;
        bready  = 1'b1;
        arvalid = 1'b0;
        araddr  = 32'd0;
        rready  = 1'b1;

        #2;
        if (bvalid !== 1'b0 || rvalid !== 1'b0) begin
            errors = errors + 1;
            $display("FAIL reset bvalid=%b rvalid=%b", bvalid, rvalid);
        end

        @(negedge clk);
        rst_n = 1'b1;

        // 20 R/W transactions covering CTRL, RO STATUS, DATA0/DATA1, WSTRB, and SLVERR
        axil_write(32'h0000_0000, 32'h0000_1234, 4'b1111, 2'b00); // 1: CTRL full write
        axil_read (32'h0000_0000, 32'h0000_1234, 2'b00);          // 2: CTRL read
        axil_write(32'h0000_0004, 32'hFFFF_FFFF, 4'b1111, 2'b00); // 3: STATUS RO write ignored
        axil_read (32'h0000_0004, 32'h5AFE_1234, 2'b00);          // 4: STATUS read

        axil_write(32'h0000_0008, 32'hAABB_CCDD, 4'b1111, 2'b00); // 5: DATA0 full write
        axil_read (32'h0000_0008, 32'hAABB_CCDD, 2'b00);          // 6: DATA0 read
        axil_write(32'h0000_0008, 32'h1122_3344, 4'b0101, 2'b00); // 7: DATA0 WSTRB bytes 0,2
        axil_read (32'h0000_0008, 32'hAA22_CC44, 2'b00);          // 8: DATA0 readback

        axil_write(32'h0000_000C, 32'hDEAD_BEEF, 4'b1111, 2'b00); // 9: DATA1 full write (bug aliases DATA0!)
        axil_read (32'h0000_000C, 32'hDEAD_BEEF, 2'b00);          // 10: DATA1 readback
        axil_read (32'h0000_0008, 32'hAA22_CC44, 2'b00);          // 11: DATA0 uncorrupted

        axil_write(32'h0000_000C, 32'h5566_7788, 4'b1010, 2'b00); // 12: DATA1 WSTRB bytes 1,3
        axil_read (32'h0000_000C, 32'h55AD_77EF, 2'b00);          // 13: DATA1 readback

        axil_write(32'h0000_0000, 32'hABCD_0001, 4'b1100, 2'b00); // 14: CTRL WSTRB upper half
        axil_read (32'h0000_0000, 32'hABCD_1234, 2'b00);          // 15: CTRL readback
        axil_read (32'h0000_0004, 32'h5AFE_1234, 2'b00);          // 16: STATUS reflects low 16 bits

        axil_write(32'h0000_0020, 32'hCAFE_F00D, 4'b1111, 2'b10); // 17: Invalid addr write -> SLVERR
        axil_read (32'h0000_0020, 32'hDEAD_BAD0, 2'b10);          // 18: Invalid addr read -> SLVERR
        axil_write(32'h0000_0002, 32'h1234_5678, 4'b1111, 2'b10); // 19: Unaligned write -> SLVERR
        axil_read (32'h0000_0002, 32'hDEAD_BAD0, 2'b10);          // 20: Unaligned read -> SLVERR

        if (errors == 0) begin
            $display("PASS tb_axi_lite_regbank");
        end else begin
            $display("FAIL tb_axi_lite_regbank errors=%0d", errors);
        end
        $finish;
    end
endmodule
