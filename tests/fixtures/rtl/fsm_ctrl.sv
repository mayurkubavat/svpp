// Curated Real-RTL Differential Fixture 5:
// FSM Controller with typedef enum, unique case, retry/error path, and reset recovery.

module fsm_ctrl (
  input  logic       clk,
  input  logic       rst_n,
  input  logic       start,
  input  logic       ack,
  input  logic       err_in,
  input  logic       abort,
  output logic [2:0] state_obs,
  output logic       busy,
  output logic       done_pulse,
  output logic       err_flag,
  output logic [3:0] ok_count,
  output logic [3:0] err_count
);
  typedef enum logic [2:0] {
    ST_IDLE  = 3'd0,
    ST_FETCH = 3'd1,
    ST_EXEC  = 3'd2,
    ST_WAIT  = 3'd3,
    ST_DONE  = 3'd4,
    ST_ERR   = 3'd5
  } state_e;

  state_e     state_q, state_d;
  logic [2:0] timer_q, timer_d;

  assign state_obs = state_q;

  always_comb begin
    state_d    = state_q;
    timer_d    = timer_q;
    busy       = 1'b1;
    done_pulse = 1'b0;
    err_flag   = 1'b0;

    unique case (state_q)
      ST_IDLE: begin
        busy    = 1'b0;
        timer_d = 3'd0;
        if (start && !abort) begin
          state_d = ST_FETCH;
        end
      end

      ST_FETCH: begin
        if (abort) begin
          state_d = ST_IDLE;
        end else if (err_in) begin
          state_d = ST_ERR;
        end else begin
          state_d = ST_EXEC;
          timer_d = 3'd2;
        end
      end

      ST_EXEC: begin
        if (abort) begin
          state_d = ST_IDLE;
        end else if (err_in) begin
          state_d = ST_ERR;
        end else if (timer_q == 3'd0) begin
          state_d = ST_WAIT;
        end else begin
          timer_d = timer_q - 3'd1;
        end
      end

      ST_WAIT: begin
        if (abort) begin
          state_d = ST_IDLE;
        end else if (err_in) begin
          state_d = ST_ERR;
        end else if (ack) begin
          state_d = ST_DONE;
        end
      end

      ST_DONE: begin
        busy       = 1'b0;
        done_pulse = 1'b1;
        state_d    = ST_IDLE;
      end

      ST_ERR: begin
        busy     = 1'b0;
        err_flag = 1'b1;
        if (!err_in) begin
          state_d = ST_IDLE;
        end
      end

      default: begin
        state_d = ST_IDLE;
      end
    endcase
  end

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      state_q   <= ST_IDLE;
      timer_q   <= 3'd0;
      ok_count  <= 4'd0;
      err_count <= 4'd0;
    end else begin
      state_q <= state_d;
      timer_q <= timer_d;
      if (state_q == ST_WAIT && state_d == ST_DONE) begin
        ok_count <= ok_count + 4'd1;
      end
      if (state_q != ST_ERR && state_d == ST_ERR) begin
        err_count <= err_count + 4'd1;
      end
    end
  end
endmodule

module fsm_ctrl_tb;
  logic       clk = 1'b0;
  logic       rst_n = 1'b0;
  logic       start = 1'b0;
  logic       ack = 1'b0;
  logic       err_in = 1'b0;
  logic       abort = 1'b0;
  logic [2:0] state_obs;
  logic       busy, done_pulse, err_flag;
  logic [3:0] ok_count, err_count;

  always #5 clk = ~clk;

  fsm_ctrl dut (
    .clk(clk),
    .rst_n(rst_n),
    .start(start),
    .ack(ack),
    .err_in(err_in),
    .abort(abort),
    .state_obs(state_obs),
    .busy(busy),
    .done_pulse(done_pulse),
    .err_flag(err_flag),
    .ok_count(ok_count),
    .err_count(err_count)
  );

  int step = 0;

  task automatic tick(input logic s, input logic a, input logic e, input logic ab);
    @(negedge clk);
    start  = s;
    ack    = a;
    err_in = e;
    abort  = ab;
    @(posedge clk);
    #1;
    $display("T%0d st=%0d busy=%b done=%b err=%b ok_c=%0d err_c=%0d",
             step, state_obs, busy, done_pulse, err_flag, ok_count, err_count);
    step = step + 1;
  endtask

  initial begin
    #12 rst_n = 1'b1;

    // 1. Normal full transaction: IDLE -> FETCH -> EXEC(2,1,0) -> WAIT -> DONE -> IDLE
    tick(1, 0, 0, 0); // -> FETCH
    tick(0, 0, 0, 0); // -> EXEC (t=2)
    tick(0, 0, 0, 0); // EXEC (t=1)
    tick(0, 0, 0, 0); // EXEC (t=0)
    tick(0, 0, 0, 0); // -> WAIT
    tick(0, 0, 0, 0); // hold WAIT
    tick(0, 1, 0, 0); // -> DONE
    tick(0, 0, 0, 0); // -> IDLE

    // 2. Error during EXEC + sticky ST_ERR while err_in=1, then recovery
    tick(1, 0, 0, 0); // -> FETCH
    tick(0, 0, 0, 0); // -> EXEC
    tick(0, 0, 1, 0); // -> ERR
    tick(0, 0, 1, 0); // stay ERR
    tick(0, 0, 0, 0); // -> IDLE

    // 3. Soft abort during EXEC
    tick(1, 0, 0, 0); // -> FETCH
    tick(0, 0, 0, 0); // -> EXEC
    tick(0, 0, 0, 1); // -> IDLE via abort
    tick(0, 0, 0, 0); // stay IDLE

    // 4. Async reset recovery mid-WAIT
    tick(1, 0, 0, 0); // -> FETCH
    tick(0, 0, 0, 0); // -> EXEC(2)
    tick(0, 0, 0, 0); // EXEC(1)
    tick(0, 0, 0, 0); // EXEC(0)
    tick(0, 0, 0, 0); // -> WAIT
    #2 rst_n = 1'b0;
    #2 $display("ASYNC_RST st=%0d busy=%b ok_c=%0d err_c=%0d",
                state_obs, busy, ok_count, err_count);
    #2 rst_n = 1'b1;

    // 5. Post-reset clean transaction
    tick(1, 0, 0, 0); // -> FETCH
    tick(0, 0, 0, 0); // -> EXEC(2)
    tick(0, 0, 0, 0); // EXEC(1)
    tick(0, 0, 0, 0); // EXEC(0)
    tick(0, 0, 0, 0); // -> WAIT
    tick(0, 1, 0, 0); // -> DONE
    tick(0, 0, 0, 0); // -> IDLE

    $finish;
  end
endmodule
