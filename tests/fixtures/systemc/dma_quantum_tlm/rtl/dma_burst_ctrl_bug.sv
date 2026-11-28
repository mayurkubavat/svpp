module dma_burst_ctrl (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        start,
    input  logic [31:0] base_addr,
    input  logic [31:0] len,
    output logic        done_irq,
    output logic [31:0] beats_done,
    output logic [31:0] last_word
);
    logic        busy;
    logic [31:0] cur_addr;
    logic [31:0] rem;
    logic [31:0] idx;
    logic [31:0] sram [0:255];

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            busy       <= 1'b0;
            cur_addr   <= 32'd0;
            rem        <= 32'd0;
            idx        <= 32'd0;
            done_irq   <= 1'b0;
            beats_done <= 32'd0;
            last_word  <= 32'd0;
        end else if (busy) begin
            logic [31:0] wdata;
            wdata = 32'hA500_0000 + cur_addr;
            sram[cur_addr[9:2]] <= wdata;
            last_word           <= wdata;
            cur_addr            <= cur_addr + 32'd4;
            idx                 <= idx + 32'd1;
            rem                 <= rem - 32'd1;

            if (rem == 32'd1) begin
                busy       <= 1'b0;
                beats_done <= idx + 32'd1;
                done_irq   <= 1'b1;
            end
        end else if (start && (len != 32'd0)) begin
            busy       <= 1'b1;
            done_irq   <= 1'b0;
            beats_done <= 32'd0;
            cur_addr   <= base_addr;
            rem        <= (len > 32'd1) ? (len - 32'd1) : len; // BUG_DMA_SHORT_BURST
            idx        <= 32'd0;
        end
    end
endmodule
