#ifndef SVRUN_SC_FIXTURE_CDC_PULSE_SYNC_REF_HPP
#define SVRUN_SC_FIXTURE_CDC_PULSE_SYNC_REF_HPP

#include <cstdint>
#include <systemc>

namespace svrun_sc_fixtures {

struct CdcPulseSyncRef : sc_core::sc_module {
    sc_core::sc_in<bool>               clk_a{"clk_a"};
    sc_core::sc_in<bool>               clk_b{"clk_b"};
    sc_core::sc_in<bool>               rst_n{"rst_n"};
    sc_core::sc_in<bool>               pulse_in{"pulse_in"};
    sc_core::sc_in<sc_dt::sc_lv<8>>    data_in{"data_in"};
    sc_core::sc_out<bool>              pulse_out{"pulse_out"};
    sc_core::sc_out<bool>              toggle_dbg{"toggle_dbg"};
    sc_core::sc_out<sc_dt::sc_lv<8>>   data_out{"data_out"};

    sc_core::sc_signal<bool>             req_toggle_a{"req_toggle_a"};
    sc_core::sc_signal<sc_dt::sc_lv<8>>  data_hold_a{"data_hold_a"};
    sc_core::sc_signal<bool>             sync_b1{"sync_b1"};
    sc_core::sc_signal<bool>             sync_b2{"sync_b2"};
    sc_core::sc_signal<bool>             sync_b3{"sync_b3"};

    explicit CdcPulseSyncRef(sc_core::sc_module_name nm) : sc_module(nm) {
        SC_METHOD(domain_a);
        sensitive << clk_a.pos() << rst_n.neg();

        SC_METHOD(domain_b);
        sensitive << clk_b.pos() << rst_n.neg();

        SC_METHOD(comb_dbg);
        sensitive << req_toggle_a;
    }

    void domain_a() {
        if (!rst_n.read()) {
            req_toggle_a.write(false);
            data_hold_a.write(sc_dt::sc_lv<8>(0));
        } else if (clk_a.posedge() && pulse_in.read()) {
            req_toggle_a.write(!req_toggle_a.read());
            data_hold_a.write(data_in.read());
        }
    }

    void comb_dbg() {
        toggle_dbg.write(req_toggle_a.read());
    }

    void domain_b() {
        if (!rst_n.read()) {
            sync_b1.write(false);
            sync_b2.write(false);
            sync_b3.write(false);
            pulse_out.write(false);
            data_out.write(sc_dt::sc_lv<8>(0));
        } else if (clk_b.posedge()) {
            const bool b1 = sync_b1.read();
            const bool b2 = sync_b2.read();
            const bool b3 = sync_b3.read();
            const bool edge = (b2 != b3);

            sync_b1.write(req_toggle_a.read());
            sync_b2.write(b1);
            sync_b3.write(b2);
            pulse_out.write(edge);
            if (edge) {
                data_out.write(data_hold_a.read());
            }
        }
    }
};

} // namespace svrun_sc_fixtures

#ifdef SVRUN_SC_STANDALONE_TEST
#include <iostream>

int sc_main(int, char**) {
    // clk_a = 10ns (first posedge at 5ns), clk_b = 14ns (first posedge at 7ns)
    sc_core::sc_clock clk_a("clk_a", 10, sc_core::SC_NS, 0.5, 5, sc_core::SC_NS, true);
    sc_core::sc_clock clk_b("clk_b", 14, sc_core::SC_NS, 0.5, 7, sc_core::SC_NS, true);
    sc_core::sc_signal<bool> rst_n{"rst_n"};
    sc_core::sc_signal<bool> pulse_in{"pulse_in"};
    sc_core::sc_signal<sc_dt::sc_lv<8>> data_in{"data_in"};
    sc_core::sc_signal<bool> pulse_out{"pulse_out"};
    sc_core::sc_signal<bool> toggle_dbg{"toggle_dbg"};
    sc_core::sc_signal<sc_dt::sc_lv<8>> data_out{"data_out"};

    svrun_sc_fixtures::CdcPulseSyncRef dut("cdc_pulse_sync_ref");
    dut.clk_a(clk_a);
    dut.clk_b(clk_b);
    dut.rst_n(rst_n);
    dut.pulse_in(pulse_in);
    dut.data_in(data_in);
    dut.pulse_out(pulse_out);
    dut.toggle_dbg(toggle_dbg);
    dut.data_out(data_out);

    rst_n.write(false);
    pulse_in.write(false);
    data_in.write(sc_dt::sc_lv<8>(0));
    sc_core::sc_start(8, sc_core::SC_NS); // t = 8ns
    if (toggle_dbg.read() || pulse_out.read() || data_out.read().to_uint() != 0) {
        std::cerr << "FAIL: reset outputs non-zero\n";
        return 1;
    }

    rst_n.write(true);
    sc_core::sc_start(2, sc_core::SC_NS); // t = 10ns (negedge clk_a)
    pulse_in.write(true);
    data_in.write(sc_dt::sc_lv<8>("10100101")); // 0xA5
    sc_core::sc_start(10, sc_core::SC_NS); // t = 20ns (posedge clk_a at 15ns)
    pulse_in.write(false);

    if (!toggle_dbg.read()) {
        std::cerr << "FAIL: toggle_dbg did not assert after clk_a pulse\n";
        return 1;
    }

    // Wait past clk_b edges 21, 35, 49 -> pulse_out asserts after 49ns
    sc_core::sc_start(30, sc_core::SC_NS); // t = 50ns
    if (!pulse_out.read() || data_out.read().to_uint() != 0xA5u) {
        std::cerr << "FAIL: pulse_out/data_out at 50ns got pulse=" << pulse_out.read()
                  << " data=" << data_out.read().to_string() << "\n";
        return 1;
    }

    // Advance to t = 64ns (past clk_b at 63ns; pulse_out clears, data_out stays 0xA5)
    sc_core::sc_start(14, sc_core::SC_NS); // t = 64ns
    if (pulse_out.read() || data_out.read().to_uint() != 0xA5u) {
        std::cerr << "FAIL: post-pulse state at 64ns\n";
        return 1;
    }

    // Mid-cycle async reset at t = 68ns (between clk_a 65/75 and clk_b 63/77)
    sc_core::sc_start(4, sc_core::SC_NS); // t = 68ns
    rst_n.write(false);
    sc_core::sc_start(1, sc_core::SC_NS); // t = 69ns (before any clock edge!)
    if (toggle_dbg.read() || pulse_out.read() || data_out.read().to_uint() != 0) {
        std::cerr << "FAIL: async rst_n did not immediately clear outputs at 69ns\n";
        return 1;
    }

    // Release reset and test 4-state sc_lv<8> pass-through ("10XZ0101")
    sc_core::sc_start(10, sc_core::SC_NS); // t = 79ns
    rst_n.write(true);
    sc_core::sc_start(1, sc_core::SC_NS); // t = 80ns (negedge clk_a)
    pulse_in.write(true);
    data_in.write(sc_dt::sc_lv<8>("10XZ0101"));
    sc_core::sc_start(10, sc_core::SC_NS); // t = 90ns (posedge clk_a at 85ns)
    pulse_in.write(false);

    // clk_b posedges: 91 (b1), 105 (b2), 119 (b3 -> pulse_out=1, data_out=10XZ0101)
    sc_core::sc_start(31, sc_core::SC_NS); // t = 121ns
    if (!pulse_out.read() || data_out.read().to_string() != "10XZ0101") {
        std::cerr << "FAIL: 4-state sc_lv<8> mismatch got=" << data_out.read().to_string() << "\n";
        return 1;
    }

    std::cout << "PASS cdc_pulse_sync_ref\n";
    return 0;
}
#endif // SVRUN_SC_STANDALONE_TEST

#endif // SVRUN_SC_FIXTURE_CDC_PULSE_SYNC_REF_HPP
