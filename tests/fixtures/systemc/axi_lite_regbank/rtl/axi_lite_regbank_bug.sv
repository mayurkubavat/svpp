module axi_lite_regbank (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        awvalid,
    output logic        awready,
    input  logic [31:0] awaddr,
    input  logic        wvalid,
    output logic        wready,
    input  logic [31:0] wdata,
    input  logic [3:0]  wstrb,
    output logic        bvalid,
    input  logic        bready,
    output logic [1:0]  bresp,
    input  logic        arvalid,
    output logic        arready,
    input  logic [31:0] araddr,
    output logic        rvalid,
    input  logic        rready,
    output logic [31:0] rdata,
    output logic [1:0]  rresp
);
    logic [31:0] ctrl_q;
    logic [31:0] data0_q;
    logic [31:0] data1_q;

    function automatic logic [31:0] apply_wstrb(
        input logic [31:0] old_val,
        input logic [31:0] new_val,
        input logic [3:0]  strb
    );
        logic [31:0] res;
        begin
            res = old_val;
            if (strb[0]) res[7:0]   = new_val[7:0];
            if (strb[1]) res[15:8]  = new_val[15:8];
            if (strb[2]) res[23:16] = new_val[23:16];
            if (strb[3]) res[31:24] = new_val[31:24];
            return res;
        end
    endfunction

    assign awready = !bvalid && awvalid && wvalid;
    assign wready  = !bvalid && awvalid && wvalid;
    assign arready = !rvalid;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            bvalid  <= 1'b0;
            bresp   <= 2'b00;
            rvalid  <= 1'b0;
            rdata   <= 32'd0;
            rresp   <= 2'b00;
            ctrl_q  <= 32'd0;
            data0_q <= 32'd0;
            data1_q <= 32'd0;
        end else begin
            if (bvalid && bready) begin
                bvalid <= 1'b0;
            end else if (!bvalid && awvalid && wvalid) begin
                bvalid <= 1'b1;
                if (awaddr[31:4] != 28'd0 || awaddr[1:0] != 2'b00) begin
                    bresp <= 2'b10;
                end else begin
                    bresp <= 2'b00;
                    case (awaddr[3:2])
                        2'b00: ctrl_q  <= apply_wstrb(ctrl_q, wdata, wstrb);
                        2'b01: ; // STATUS is read-only
                        2'b10: data0_q <= apply_wstrb(data0_q, wdata, wstrb);
                        2'b11: data0_q <= apply_wstrb(data0_q, wdata, wstrb); // BUG_AXIL_ALIAS
                    endcase
                end
            end

            if (rvalid && rready) begin
                rvalid <= 1'b0;
            end else if (!rvalid && arvalid) begin
                rvalid <= 1'b1;
                if (araddr[31:4] != 28'd0 || araddr[1:0] != 2'b00) begin
                    rresp <= 2'b10;
                    rdata <= 32'hDEAD_BAD0;
                end else begin
                    rresp <= 2'b00;
                    case (araddr[3:2])
                        2'b00: rdata <= ctrl_q;
                        2'b01: rdata <= {16'h5AFE, ctrl_q[15:0]};
                        2'b10: rdata <= data0_q;
                        2'b11: rdata <= data1_q;
                    endcase
                end
            end
        end
    end
endmodule
