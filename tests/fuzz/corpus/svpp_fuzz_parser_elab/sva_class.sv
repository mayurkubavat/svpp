module top;
  class Packet;
    rand bit [7:0] addr;
    rand bit [7:0] data;
    constraint c_addr { addr inside {[8'h10:8'hF0]}; }
  endclass

  logic clk = 0;
  logic req = 0, ack = 0;
  int q[$];
  property p_req_ack;
    @(posedge clk) req |-> ##1 ack;
  endproperty
  assert property (p_req_ack);
endmodule
