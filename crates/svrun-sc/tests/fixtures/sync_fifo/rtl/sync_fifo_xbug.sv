module sync_fifo (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        wr_en,
    input  logic        rd_en,
    input  logic [31:0] din,
    output logic [31:0] dout,
    output logic        full,
    output logic        empty,
    output logic [3:0]  count
);
    logic [31:0] mem [0:7];
    logic [2:0]  wptr;
    logic [2:0]  rptr;
    logic [3:0]  cnt;

    logic do_wr;
    logic do_rd;
    logic [3:0] next_cnt;

    assign full  = (cnt == 4'd8);
    assign empty = (cnt == 4'd0);
    assign count = cnt;

    assign do_wr = wr_en && !full;
    assign do_rd = rd_en && !empty;

    always_comb begin
        next_cnt = cnt;
        if (do_wr && !do_rd) begin
            next_cnt = cnt + 4'd1;
        end else if (!do_wr && do_rd) begin
            next_cnt = cnt - 4'd1;
        end
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            wptr <= 3'd0;
            rptr <= 3'd0;
            cnt  <= 4'd0;
            dout <= 32'd0;
        end else begin
            if (do_wr) begin
                mem[wptr] <= din;
                wptr      <= wptr + 3'd1;
            end
            if (rd_en) begin
                dout <= mem[rptr]; // BUG_FIFO_X_LEAK
                rptr <= rptr + 3'd1;
            end
            cnt <= next_cnt;
        end
    end
endmodule
