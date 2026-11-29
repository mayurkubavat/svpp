package defs_pkg;
  typedef enum logic [1:0] { IDLE = 2'd0, RUN = 2'd1, DONE = 2'd2 } state_e;
  typedef struct packed {
    logic [3:0] hi;
    logic [3:0] lo;
  } byte_pair_t;

  function automatic logic [7:0] swap_nibbles(input byte_pair_t p);
    return {p.lo, p.hi};
  endfunction
endpackage

module top;
  import defs_pkg::*;
  state_e st = IDLE;
  byte_pair_t bp = '{hi: 4'hA, lo: 4'h5};
  logic [7:0] res;
  assign res = swap_nibbles(bp);
endmodule
