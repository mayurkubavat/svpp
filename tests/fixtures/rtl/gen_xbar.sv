// Curated Real-RTL Differential Fixture 6:
// Generate-for / Generate-if Parameterized 4x4 Crossbar + Binary Reduction Tree.

module lane_xform #(
  parameter int DATA_W  = 16,
  parameter int LANE_ID = 0
) (
  input  logic [DATA_W-1:0] din,
  output logic [DATA_W-1:0] dout
);
  generate
    if ((LANE_ID % 2) == 0) begin : gen_even
      // Even lanes: rotate left by 4 and XOR with LANE_ID tag
      assign dout = {din[DATA_W-5:0], din[DATA_W-1:DATA_W-4]} ^ (16'h1001 * LANE_ID[15:0]);
    end else begin : gen_odd
      // Odd lanes: byte-swap and add LANE_ID offset
      assign dout = {din[7:0], din[15:8]} + (16'h0101 * LANE_ID[15:0]);
    end
  endgenerate
endmodule

module gen_xbar #(
  parameter int N      = 4,
  parameter int DATA_W = 16
) (
  input  logic [N*DATA_W-1:0] in_flat,
  input  logic [N*2-1:0]      sel_flat,
  output logic [N*DATA_W-1:0] out_flat,
  output logic [DATA_W-1:0]   tree_xor,
  output logic [DATA_W-1:0]   tree_sum
);
  logic [DATA_W-1:0] xformed [0:N-1];
  logic [DATA_W-1:0] routed  [0:N-1];

  genvar i;
  generate
    for (i = 0; i < N; i = i + 1) begin : gen_lane
      lane_xform #(
        .DATA_W(DATA_W),
        .LANE_ID(i)
      ) u_lane (
        .din(in_flat[i*DATA_W +: DATA_W]),
        .dout(xformed[i])
      );
    end
  endgenerate

  genvar o;
  generate
    for (o = 0; o < N; o = o + 1) begin : gen_mux
      wire [1:0] sel_o = sel_flat[o*2 +: 2];
      assign routed[o] = xformed[sel_o];
      assign out_flat[o*DATA_W +: DATA_W] = routed[o];
    end
  endgenerate

  // 2-level binary reduction tree for N=4
  logic [DATA_W-1:0] lvl1_xor [0:(N/2)-1];
  logic [DATA_W-1:0] lvl1_sum [0:(N/2)-1];

  genvar r;
  generate
    for (r = 0; r < N / 2; r = r + 1) begin : gen_red_l1
      assign lvl1_xor[r] = routed[2*r] ^ routed[2*r + 1];
      assign lvl1_sum[r] = routed[2*r] + routed[2*r + 1];
    end
  endgenerate

  assign tree_xor = lvl1_xor[0] ^ lvl1_xor[1];
  assign tree_sum = lvl1_sum[0] + lvl1_sum[1];
endmodule

module gen_xbar_tb;
  localparam int N = 4;
  localparam int DATA_W = 16;

  logic [N*DATA_W-1:0] in_flat;
  logic [N*2-1:0]      sel_flat;
  logic [N*DATA_W-1:0] out_flat;
  logic [DATA_W-1:0]   tree_xor;
  logic [DATA_W-1:0]   tree_sum;

  gen_xbar #(.N(N), .DATA_W(DATA_W)) dut (
    .in_flat(in_flat),
    .sel_flat(sel_flat),
    .out_flat(out_flat),
    .tree_xor(tree_xor),
    .tree_sum(tree_sum)
  );

  task automatic check_vec(
    input int tag,
    input logic [63:0] din,
    input logic [7:0]  sel
  );
    in_flat  = din;
    sel_flat = sel;
    #2;
    $display("V%0d sel=%02h out=%04h_%04h_%04h_%04h xor=%04h sum=%04h",
             tag, sel_flat,
             out_flat[63:48], out_flat[47:32], out_flat[31:16], out_flat[15:0],
             tree_xor, tree_sum);
  endtask

  initial begin
    // Identity routing: out0<-0, out1<-1, out2<-2, out3<-3 -> {2'd3, 2'd2, 2'd1, 2'd0} = 8'hE4
    check_vec(0, 64'h1234_5678_9ABC_DEF0, 8'hE4);
    // Reverse routing: {2'd0, 2'd1, 2'd2, 2'd3} = 8'h1B
    check_vec(1, 64'h1234_5678_9ABC_DEF0, 8'h1B);
    // Rotate left by 1: {2'd2, 2'd1, 2'd0, 2'd3} = 8'h93
    check_vec(2, 64'hCAFE_BABE_DEAD_BEEF, 8'h93);
    // Broadcast lane 1 to all outputs: {2'd1, 2'd1, 2'd1, 2'd1} = 8'h55
    check_vec(3, 64'h00FF_AA55_1357_2468, 8'h55);
    // Mixed pair routing: {2'd3, 2'd0, 2'd3, 2'd2} = 8'hCE
    check_vec(4, 64'h8001_7FFF_F00F_0FF0, 8'hCE);
    $finish;
  end
endmodule
