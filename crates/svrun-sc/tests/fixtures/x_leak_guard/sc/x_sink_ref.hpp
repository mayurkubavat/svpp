#ifndef SVRUN_SC_FIXTURE_X_SINK_REF_HPP
#define SVRUN_SC_FIXTURE_X_SINK_REF_HPP

#include <cstdint>
#include <systemc>

namespace svrun_sc_fixtures {

// 2-state SystemC reference model for x_pipe_dut (clean known-data behavior)
struct XSinkRef : sc_core::sc_module {
    sc_core::sc_in<bool>               clk{"clk"};
    sc_core::sc_in<bool>               rst_n{"rst_n"};
    sc_core::sc_in<bool>               inject_x{"inject_x"};
    sc_core::sc_in<sc_dt::sc_uint<8>>  din{"din"};
    sc_core::sc_out<sc_dt::sc_uint<8>> rtl_bus{"rtl_bus"};
    sc_core::sc_out<sc_dt::sc_uint<8>> dout{"dout"};
    sc_core::sc_out<bool>              parity{"parity"};

    explicit XSinkRef(sc_core::sc_module_name nm) : sc_module(nm) {
        SC_METHOD(comb);
        sensitive << inject_x << din;

        SC_METHOD(seq);
        sensitive << clk.pos() << rst_n.neg();
        dont_initialize();
    }

    void comb() {
        // 2-state reference model assumes clean din even if inject_x toggles
        (void)inject_x.read();
        rtl_bus.write(din.read());
    }

    void seq() {
        if (!rst_n.read()) {
            dout.write(0);
            parity.write(false);
        } else {
            uint8_t bus_val = static_cast<uint8_t>(din.read());
            uint8_t next_out = static_cast<uint8_t>(bus_val + 1u);
            dout.write(next_out);
            bool p = false;
            for (int i = 0; i < 8; ++i) {
                if ((bus_val & (1u << i)) != 0u) {
                    p = !p;
                }
            }
            parity.write(p);
        }
    }
};

// Pure 2-state SV->SC sink module for testing XGuardEvent on bus_in crossing
struct XSinkConsumer : sc_core::sc_module {
    sc_core::sc_in<sc_dt::sc_uint<8>>  bus_in{"bus_in"};
    sc_core::sc_out<sc_dt::sc_uint<8>> bus_out{"bus_out"};
    sc_core::sc_out<bool>              nonzero{"nonzero"};

    explicit XSinkConsumer(sc_core::sc_module_name nm) : sc_module(nm) {
        SC_METHOD(eval);
        sensitive << bus_in;
    }

    void eval() {
        uint8_t v = static_cast<uint8_t>(bus_in.read());
        bus_out.write(static_cast<uint8_t>(v ^ 0x55u));
        nonzero.write(v != 0u);
    }
};

} // namespace svrun_sc_fixtures

#ifdef SVRUN_SC_STANDALONE_TEST
#include <cassert>
#include <iostream>

int sc_main(int, char**) {
    sc_core::sc_clock                  clk{"clk", 10, sc_core::SC_NS, 0.5, 5, sc_core::SC_NS, true};
    sc_core::sc_signal<bool>           rst_n{"rst_n"};
    sc_core::sc_signal<bool>           inject_x{"inject_x"};
    sc_core::sc_signal<sc_dt::sc_uint<8>> din{"din"}, rtl_bus{"rtl_bus"}, dout{"dout"};
    sc_core::sc_signal<bool>           parity{"parity"};

    svrun_sc_fixtures::XSinkRef ref("x_sink_ref");
    ref.clk(clk);
    ref.rst_n(rst_n);
    ref.inject_x(inject_x);
    ref.din(din);
    ref.rtl_bus(rtl_bus);
    ref.dout(dout);
    ref.parity(parity);

    sc_core::sc_signal<sc_dt::sc_uint<8>> c_out{"c_out"};
    sc_core::sc_signal<bool>              c_nz{"c_nz"};
    svrun_sc_fixtures::XSinkConsumer consumer("x_sink_consumer");
    consumer.bus_in(rtl_bus);
    consumer.bus_out(c_out);
    consumer.nonzero(c_nz);

    rst_n.write(true);
    inject_x.write(false);
    din.write(0);
    sc_core::sc_start(sc_core::SC_ZERO_TIME);

    rst_n.write(false);
    sc_core::sc_start(2, sc_core::SC_NS);
    assert(dout.read() == 0 && parity.read() == false);

    rst_n.write(true);
    din.write(0x2Au); // parity = 1 (bits 1,3,5 -> odd)
    sc_core::sc_start(8, sc_core::SC_NS); // crosses posedge at 5ns, lands at 10ns
    assert(rtl_bus.read() == 0x2Au);
    assert(dout.read() == 0x2Bu);
    assert(parity.read() == true);
    assert(c_out.read() == (0x2Au ^ 0x55u) && c_nz.read() == true);

    din.write(0x03u); // parity = 0 (even)
    sc_core::sc_start(10, sc_core::SC_NS); // crosses posedge at 15ns, lands at 20ns
    assert(dout.read() == 0x04u);
    assert(parity.read() == false);

    std::cout << "PASS x_sink_ref_standalone\n";
    return 0;
}
#endif // SVRUN_SC_STANDALONE_TEST

#endif // SVRUN_SC_FIXTURE_X_SINK_REF_HPP
