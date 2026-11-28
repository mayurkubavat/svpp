module sig_types_dut (
    input  logic               in_bool,
    output logic               out_bool,
    input  logic [0:0]         in_u1,
    output logic [0:0]         out_u1,
    input  logic [31:0]        in_u32,
    output logic [31:0]        out_u32,
    input  logic [63:0]        in_u64,
    output logic [63:0]        out_u64,
    input  logic signed [15:0] in_i16,
    output logic signed [15:0] out_i16,
    input  logic signed [63:0] in_i64,
    output logic signed [63:0] out_i64,
    input  logic [127:0]       in_bv128,
    output logic [127:0]       out_bv128,
    input  logic [71:0]        in_lv72,
    output logic [71:0]        out_lv72,
    input  logic               in_l,
    output logic               out_l
);
    assign out_bool  = ~in_bool;
    assign out_u1    = in_u1 ^ 1'b1;
    assign out_u32   = in_u32 + 32'd1;
    assign out_u64   = in_u64 ^ 64'hA5A5_A5A5_5A5A_5A5A;
    assign out_i16   = in_i16 - 16'sd3;
    assign out_i64   = in_i64 + 64'sd7;
    assign out_bv128 = ~in_bv128;
    assign out_lv72  = in_lv72;
    assign out_l     = in_l;
endmodule
