module tb_cdc_pulse_sync;
    logic       clk_a = 1'b0;
    logic       clk_b = 1'b0;
    logic       rst_n = 1'b0;
    logic       pulse_in = 1'b0;
    logic [7:0] data_in = 8'h00;
    logic       pulse_out;
    logic       toggle_dbg;
    logic [7:0] data_out;

    always #5 clk_a = ~clk_a; // 10ns period (posedge 5, 15, 25, 35, 45, 55, 65, 75, 85...)
    always #7 clk_b = ~clk_b; // 14ns period (posedge 7, 21, 35, 49, 63, 77, 91...)

    cdc_pulse_sync u_dut (
        .clk_a      (clk_a),
        .clk_b      (clk_b),
        .rst_n      (rst_n),
        .pulse_in   (pulse_in),
        .data_in    (data_in),
        .pulse_out  (pulse_out),
        .toggle_dbg (toggle_dbg),
        .data_out   (data_out)
    );

    integer errors;

    initial begin
        errors = 0;
        rst_n  = 1'b0;
        #8; // t = 8ns (after clk_a@5 and clk_b@7)
        if (toggle_dbg !== 1'b0 || pulse_out !== 1'b0 || data_out !== 8'h00) begin
            errors = errors + 1;
            $display("FAIL cdc_pulse_sync reset t=%0t", $time);
        end

        rst_n = 1'b1;
        #2; // t = 10ns (negedge clk_a)
        pulse_in = 1'b1;
        data_in  = 8'hA5;
        #10; // t = 20ns (after posedge clk_a at 15ns)
        pulse_in = 1'b0;

        if (toggle_dbg !== 1'b1) begin
            errors = errors + 1;
            $display("FAIL cdc_pulse_sync toggle_dbg t=%0t got=%b", $time, toggle_dbg);
        end

        // Wait to t = 50ns (just after clk_b posedge at 49ns)
        #30;
        if (pulse_out !== 1'b1 || data_out !== 8'hA5) begin
            errors = errors + 1;
            $display("FAIL cdc_pulse_sync pulse1 t=%0t pulse=%b data=0x%02x", $time, pulse_out, data_out);
        end

        // Wait to t = 64ns (just after clk_b posedge at 63ns)
        #14;
        if (pulse_out !== 1'b0 || data_out !== 8'hA5) begin
            errors = errors + 1;
            $display("FAIL cdc_pulse_sync post-pulse1 t=%0t pulse=%b data=0x%02x", $time, pulse_out, data_out);
        end

        // Assert rst_n = 0 mid-cycle at t = 68ns (between clk_a 65/75 and clk_b 63/77)
        #4;
        rst_n = 1'b0;
        #1; // t = 69ns (before any clock edge!)
        if (toggle_dbg !== 1'b0 || pulse_out !== 1'b0 || data_out !== 8'h00) begin
            errors = errors + 1;
            $display("FAIL cdc_pulse_sync async rst_n mid-cycle t=%0t tog=%b pulse=%b data=0x%02x",
                     $time, toggle_dbg, pulse_out, data_out);
        end

        // Release reset and send second pulse with 4-state value 8'b10XZ_0101
        #10; // t = 79ns
        rst_n = 1'b1;
        #1; // t = 80ns (negedge clk_a)
        pulse_in = 1'b1;
        data_in  = 8'b10xz_0101;
        #10; // t = 90ns (sampled at 85ns)
        pulse_in = 1'b0;

        // clk_b posedges: 91 (b1), 105 (b2), 119 (b3 -> pulse_out=1, data_out=10xz0101)
        #31; // t = 121ns
        if (pulse_out !== 1'b1 || data_out !== 8'b10xz_0101) begin
            errors = errors + 1;
            $display("FAIL cdc_pulse_sync pulse2 t=%0t pulse=%b data=%b", $time, pulse_out, data_out);
        end

        if (errors == 0) begin
            $display("PASS cdc_pulse_sync");
        end
        $finish;
    end
endmodule
