`timescale 1ns / 1ps
`default_nettype none
`define WIDTH 8
`define ADD(a, b=1) ((a) + (b))
`ifdef WIDTH
  logic [`WIDTH-1:0] x = `ADD(3, 4);
`elsif OTHER
  logic y;
`else
  logic z;
`endif
`undef WIDTH
`default_nettype wire
