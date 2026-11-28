#ifndef SVRUN_SC_FIXTURE_SYNC_FIFO_REF_HPP
#define SVRUN_SC_FIXTURE_SYNC_FIFO_REF_HPP

#include <cstdint>
#include <systemc>

namespace svrun_sc_fixtures {

struct SyncFifoRef : sc_core::sc_module {
    sc_core::sc_in<bool>               clk{"clk"};
    sc_core::sc_in<bool>               rst_n{"rst_n"};
    sc_core::sc_in<bool>               wr_en{"wr_en"};
    sc_core::sc_in<bool>               rd_en{"rd_en"};
    sc_core::sc_in<sc_dt::sc_uint<32>> din{"din"};
    sc_core::sc_out<sc_dt::sc_uint<32>> dout{"dout"};
    sc_core::sc_out<bool>              full{"full"};
    sc_core::sc_out<bool>              empty{"empty"};
    sc_core::sc_out<sc_dt::sc_uint<4>> count{"count"};

    uint32_t mem[8]{0, 0, 0, 0, 0, 0, 0, 0};
    uint8_t  wptr{0};
    uint8_t  rptr{0};
    uint8_t  cnt{0};

    explicit SyncFifoRef(sc_core::sc_module_name nm) : sc_module(nm) {
        SC_METHOD(seq);
        sensitive << clk.pos() << rst_n.neg();
    }

    void seq() {
        if (!rst_n.read()) {
            wptr = 0u;
            rptr = 0u;
            cnt  = 0u;
            dout.write(0u);
            full.write(false);
            empty.write(true);
            count.write(0);
        } else if (clk.posedge()) {
            bool is_full  = (cnt == 8u);
            bool is_empty = (cnt == 0u);
            bool do_wr    = wr_en.read() && !is_full;
            bool do_rd    = rd_en.read() && !is_empty;

            if (do_wr) {
                mem[wptr & 7u] = static_cast<uint32_t>(din.read());
                wptr = static_cast<uint8_t>((wptr + 1u) & 7u);
            }
            if (do_rd) {
                dout.write(mem[rptr & 7u]);
                rptr = static_cast<uint8_t>((rptr + 1u) & 7u);
            }

            uint8_t next_cnt = static_cast<uint8_t>(cnt + (do_wr ? 1u : 0u) - (do_rd ? 1u : 0u));
            cnt = next_cnt;
            full.write(next_cnt == 8u);
            empty.write(next_cnt == 0u);
            count.write(next_cnt);
        }
    }
};

} // namespace svrun_sc_fixtures

#ifdef SVRUN_SC_STANDALONE_TEST
#include <cassert>
#include <iostream>

int sc_main(int, char**) {
    sc_core::sc_clock                  clk{"clk", 10, sc_core::SC_NS, 0.5, 5, sc_core::SC_NS, true};
    sc_core::sc_signal<bool>           rst_n{"rst_n"}, wr_en{"wr_en"}, rd_en{"rd_en"};
    sc_core::sc_signal<sc_dt::sc_uint<32>> din{"din"}, dout{"dout"};
    sc_core::sc_signal<bool>           full{"full"}, empty{"empty"};
    sc_core::sc_signal<sc_dt::sc_uint<4>> count{"count"};

    svrun_sc_fixtures::SyncFifoRef dut("sync_fifo_ref");
    dut.clk(clk);
    dut.rst_n(rst_n);
    dut.wr_en(wr_en);
    dut.rd_en(rd_en);
    dut.din(din);
    dut.dout(dout);
    dut.full(full);
    dut.empty(empty);
    dut.count(count);

    // Direct t=0 rst_n=0 initialization (without a 1 -> 0 edge)
    rst_n.write(false);
    wr_en.write(false); rd_en.write(false); din.write(0);
    sc_core::sc_start(sc_core::SC_ZERO_TIME);
    assert(empty.read() == true && full.read() == false && count.read() == 0 && dout.read() == 0);

    sc_core::sc_start(2, sc_core::SC_NS);
    assert(empty.read() == true && full.read() == false && count.read() == 0 && dout.read() == 0);

    rst_n.write(true);
    sc_core::sc_start(8, sc_core::SC_NS); // settle at t=10ns (negedge)

    // Fill to depth 8
    for (uint32_t i = 0; i < 8u; ++i) {
        wr_en.write(true); rd_en.write(false); din.write(0xA000u + i);
        sc_core::sc_start(10, sc_core::SC_NS);
    }
    assert(full.read() == true && empty.read() == false && count.read() == 8);

    // Overflow write ignored
    wr_en.write(true); rd_en.write(false); din.write(0xDEADBEEFu);
    sc_core::sc_start(10, sc_core::SC_NS);
    assert(full.read() == true && count.read() == 8);

    // Pop 4
    wr_en.write(false); rd_en.write(true);
    for (uint32_t i = 0; i < 4u; ++i) {
        sc_core::sc_start(10, sc_core::SC_NS);
        assert(dout.read() == 0xA000u + i);
    }
    assert(count.read() == 4 && full.read() == false && empty.read() == false);

    // Simultaneous R/W for 4 cycles
    wr_en.write(true); rd_en.write(true);
    for (uint32_t i = 0; i < 4u; ++i) {
        din.write(0xB000u + i);
        sc_core::sc_start(10, sc_core::SC_NS);
        assert(dout.read() == 0xA004u + i);
        assert(count.read() == 4);
    }

    // Drain remaining 4
    wr_en.write(false); rd_en.write(true);
    for (uint32_t i = 0; i < 4u; ++i) {
        sc_core::sc_start(10, sc_core::SC_NS);
        assert(dout.read() == 0xB000u + i);
    }
    assert(empty.read() == true && full.read() == false && count.read() == 0);

    // Empty read guarded (dout preserved)
    wr_en.write(false); rd_en.write(true);
    sc_core::sc_start(10, sc_core::SC_NS);
    assert(empty.read() == true && dout.read() == 0xB003u);

    // Async 1 -> 0 rst_n pulse clears dout and state mid-cycle
    rd_en.write(false);
    rst_n.write(false);
    sc_core::sc_start(1, sc_core::SC_NS);
    assert(empty.read() == true && full.read() == false && count.read() == 0 && dout.read() == 0u);

    std::cout << "PASS sync_fifo_ref_standalone\n";
    return 0;
}
#endif // SVRUN_SC_STANDALONE_TEST

#endif // SVRUN_SC_FIXTURE_SYNC_FIFO_REF_HPP
