#ifndef SVRUN_SC_FIXTURE_RR_ARBITER_REF_HPP
#define SVRUN_SC_FIXTURE_RR_ARBITER_REF_HPP

#include <cstdint>
#include <systemc>

namespace svrun_sc_fixtures {

struct RrArbiterRef : sc_core::sc_module {
    sc_core::sc_in<bool>              clk{"clk"};
    sc_core::sc_in<bool>              rst_n{"rst_n"};
    sc_core::sc_in<sc_dt::sc_uint<4>> req{"req"};
    sc_core::sc_in<bool>              lock{"lock"};
    sc_core::sc_out<sc_dt::sc_uint<4>> gnt{"gnt"};
    sc_core::sc_out<sc_dt::sc_uint<2>> last_ptr{"last_ptr"};

    sc_core::sc_signal<sc_dt::sc_uint<2>> ptr_q{"ptr_q"};
    sc_core::sc_signal<sc_dt::sc_uint<4>> gnt_q{"gnt_q"};

    explicit RrArbiterRef(sc_core::sc_module_name nm) : sc_module(nm) {
        SC_METHOD(comb_gnt);
        sensitive << rst_n << req << lock << ptr_q << gnt_q;

        SC_METHOD(seq_ptr);
        sensitive << clk.pos() << rst_n.neg();
    }

    static uint8_t compute_gnt(bool rst_n_v, uint8_t req_v, bool lock_v, uint8_t ptr_v, uint8_t gnt_q_v) {
        if (!rst_n_v) {
            return 0;
        }
        if (lock_v && ((req_v & gnt_q_v) != 0)) {
            return gnt_q_v;
        }
        for (uint8_t i = 0; i < 4; ++i) {
            const uint8_t idx = static_cast<uint8_t>((ptr_v + 1u + i) & 3u);
            if ((req_v & static_cast<uint8_t>(1u << idx)) != 0) {
                return static_cast<uint8_t>(1u << idx);
            }
        }
        return 0;
    }

    static uint8_t encode_winner(uint8_t gnt_v) {
        if ((gnt_v & 0x1u) != 0) return 0;
        if ((gnt_v & 0x2u) != 0) return 1;
        if ((gnt_v & 0x4u) != 0) return 2;
        if ((gnt_v & 0x8u) != 0) return 3;
        return 0;
    }

    void comb_gnt() {
        const uint8_t g = compute_gnt(
            rst_n.read(),
            static_cast<uint8_t>(req.read().to_uint()),
            lock.read(),
            static_cast<uint8_t>(ptr_q.read().to_uint()),
            static_cast<uint8_t>(gnt_q.read().to_uint()));
        gnt.write(g);
        last_ptr.write(ptr_q.read());
    }

    void seq_ptr() {
        if (!rst_n.read()) {
            ptr_q.write(3);
            gnt_q.write(0);
        } else {
            const uint8_t cur_gnt = compute_gnt(
                true,
                static_cast<uint8_t>(req.read().to_uint()),
                lock.read(),
                static_cast<uint8_t>(ptr_q.read().to_uint()),
                static_cast<uint8_t>(gnt_q.read().to_uint()));
            gnt_q.write(cur_gnt);
            if (cur_gnt != 0) {
                ptr_q.write(encode_winner(cur_gnt));
            }
        }
    }
};

} // namespace svrun_sc_fixtures

#ifdef SVRUN_SC_STANDALONE_TEST
#include <iostream>

int sc_main(int, char**) {
    sc_core::sc_clock clk("clk", 10, sc_core::SC_NS, 0.5, 5, sc_core::SC_NS, true);
    sc_core::sc_signal<bool> rst_n{"rst_n"};
    sc_core::sc_signal<sc_dt::sc_uint<4>> req{"req"};
    sc_core::sc_signal<bool> lock{"lock"};
    sc_core::sc_signal<sc_dt::sc_uint<4>> gnt{"gnt"};
    sc_core::sc_signal<sc_dt::sc_uint<2>> last_ptr{"last_ptr"};

    svrun_sc_fixtures::RrArbiterRef dut("rr_arbiter_ref");
    dut.clk(clk);
    dut.rst_n(rst_n);
    dut.req(req);
    dut.lock(lock);
    dut.gnt(gnt);
    dut.last_ptr(last_ptr);

    rst_n.write(false);
    req.write(0);
    lock.write(false);
    sc_core::sc_start(12, sc_core::SC_NS);
    if (gnt.read().to_uint() != 0 || last_ptr.read().to_uint() != 3) {
        std::cerr << "FAIL: reset state mismatch\n";
        return 1;
    }

    rst_n.write(true);
    req.write(0xF);
    lock.write(false);

    // 4-master rotating fairness: 0001 -> 0010 -> 0100 -> 1000 -> 0001 ...
    const uint8_t exp_gnts[8] = {1, 2, 4, 8, 1, 2, 4, 8};
    const uint8_t exp_ptrs[8] = {0, 1, 2, 3, 0, 1, 2, 3};
    for (int i = 0; i < 8; ++i) {
        sc_core::sc_start(1, sc_core::SC_NS);
        if (gnt.read().to_uint() != exp_gnts[i]) {
            std::cerr << "FAIL: cycle " << i << " gnt=" << gnt.read().to_uint()
                      << " exp=" << static_cast<unsigned>(exp_gnts[i]) << "\n";
            return 1;
        }
        sc_core::sc_start(9, sc_core::SC_NS);
        if (last_ptr.read().to_uint() != exp_ptrs[i]) {
            std::cerr << "FAIL: cycle " << i << " last_ptr=" << last_ptr.read().to_uint()
                      << " exp=" << static_cast<unsigned>(exp_ptrs[i]) << "\n";
            return 1;
        }
    }

    // Lock burst: master 0 wins, then lock holds master 0 for 2 extra cycles
    sc_core::sc_start(1, sc_core::SC_NS);
    if (gnt.read().to_uint() != 1) {
        std::cerr << "FAIL: pre-lock gnt != 1\n";
        return 1;
    }
    sc_core::sc_start(9, sc_core::SC_NS); // last_ptr=0, gnt_q=1
    lock.write(true);
    for (int i = 0; i < 2; ++i) {
        sc_core::sc_start(1, sc_core::SC_NS);
        if (gnt.read().to_uint() != 1) {
            std::cerr << "FAIL: locked cycle " << i << " gnt=" << gnt.read().to_uint() << "\n";
            return 1;
        }
        sc_core::sc_start(9, sc_core::SC_NS);
    }

    // Release lock -> master 1 wins next
    lock.write(false);
    sc_core::sc_start(1, sc_core::SC_NS);
    if (gnt.read().to_uint() != 2) {
        std::cerr << "FAIL: post-lock gnt=" << gnt.read().to_uint() << " exp=2\n";
        return 1;
    }

    std::cout << "PASS rr_arbiter_ref\n";
    return 0;
}
#endif // SVRUN_SC_STANDALONE_TEST

#endif // SVRUN_SC_FIXTURE_RR_ARBITER_REF_HPP
