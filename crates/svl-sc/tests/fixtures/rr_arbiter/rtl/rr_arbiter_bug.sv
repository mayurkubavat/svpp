module rr_arbiter (
    input  logic       clk,
    input  logic       rst_n,
    input  logic [3:0] req,
    input  logic       lock,
    output logic [3:0] gnt,
    output logic [1:0] last_ptr
);
    logic [1:0] ptr_q;
    logic [3:0] gnt_q;
    logic [1:0] win_idx;

    always_comb begin
        logic [1:0] cand;
        logic       found;
        gnt     = 4'b0000;
        win_idx = 2'd0;
        found   = 1'b0;

        if (rst_n) begin
            if (lock && ((req & gnt_q) != 4'b0000)) begin
                gnt = gnt_q;
                case (gnt_q)
                    4'b0001: win_idx = 2'd0;
                    4'b0010: win_idx = 2'd1;
                    4'b0100: win_idx = 2'd2;
                    4'b1000: win_idx = 2'd3;
                    default: win_idx = 2'd0;
                endcase
            end else begin
                for (int i = 0; i < 4; i = i + 1) begin
                    cand = ptr_q + 2'd1 + i[1:0];
                    if (!found && req[cand]) begin
                        gnt     = (4'b0001 << cand);
                        win_idx = cand;
                        found   = 1'b1;
                    end
                end
            end
        end
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            ptr_q <= 2'd3;
            gnt_q <= 4'b0000;
        end else begin
            gnt_q <= gnt;
            if ((gnt != 4'b0000) && !(req[0] && req[2])) begin // BUG_ARB_STARVE
                ptr_q <= win_idx;
            end
        end
    end

    assign last_ptr = ptr_q;
endmodule
