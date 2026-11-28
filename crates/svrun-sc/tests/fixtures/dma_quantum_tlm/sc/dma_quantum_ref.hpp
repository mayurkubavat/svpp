#ifndef SVRUN_SC_FIXTURE_DMA_QUANTUM_REF_HPP
#define SVRUN_SC_FIXTURE_DMA_QUANTUM_REF_HPP

#include <array>
#include <cstdint>
#include <cstring>
#include <systemc>
#include <tlm>
#include <tlm_utils/simple_initiator_socket.h>
#include <tlm_utils/simple_target_socket.h>
#include <tlm_utils/tlm_quantumkeeper.h>

namespace svrun_sc_fixtures {

struct SramTlmTarget : sc_core::sc_module {
    tlm_utils::simple_target_socket<SramTlmTarget, 32> target{"target"};
    static constexpr size_t kSramWords = 256;
    std::array<uint32_t, kSramWords> mem{};
    uint64_t txn_count{0};

    explicit SramTlmTarget(sc_core::sc_module_name nm) : sc_module(nm) {
        target.register_b_transport(this, &SramTlmTarget::b_transport);
    }

    void b_transport(tlm::tlm_generic_payload& gp, sc_core::sc_time& delay) {
        const uint64_t addr = gp.get_address();
        const unsigned int len = gp.get_data_length();
        unsigned char* ptr = gp.get_data_ptr();

        if ((addr & 0x3ULL) != 0 || len != 4 || ptr == nullptr || (addr >> 2) >= kSramWords) {
            gp.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);
            return;
        }

        const size_t word_idx = static_cast<size_t>(addr >> 2);
        if (gp.get_command() == tlm::TLM_WRITE_COMMAND) {
            uint32_t val = static_cast<uint32_t>(ptr[0]) |
                           (static_cast<uint32_t>(ptr[1]) << 8) |
                           (static_cast<uint32_t>(ptr[2]) << 16) |
                           (static_cast<uint32_t>(ptr[3]) << 24);
            mem[word_idx] = val;
            gp.set_response_status(tlm::TLM_OK_RESPONSE);
        } else if (gp.get_command() == tlm::TLM_READ_COMMAND) {
            const uint32_t val = mem[word_idx];
            ptr[0] = static_cast<unsigned char>(val & 0xFFu);
            ptr[1] = static_cast<unsigned char>((val >> 8) & 0xFFu);
            ptr[2] = static_cast<unsigned char>((val >> 16) & 0xFFu);
            ptr[3] = static_cast<unsigned char>((val >> 24) & 0xFFu);
            gp.set_response_status(tlm::TLM_OK_RESPONSE);
        } else {
            gp.set_response_status(tlm::TLM_COMMAND_ERROR_RESPONSE);
            return;
        }

        ++txn_count;
        delay += sc_core::sc_time(10, sc_core::SC_NS);
    }
};

struct DmaQuantumMaster : sc_core::sc_module {
    tlm_utils::simple_initiator_socket<DmaQuantumMaster, 32> initiator{"initiator"};

    sc_core::sc_in<bool>               clk{"clk"};
    sc_core::sc_in<bool>               rst_n{"rst_n"};
    sc_core::sc_in<bool>               start{"start"};
    sc_core::sc_in<sc_dt::sc_uint<32>> base_addr{"base_addr"};
    sc_core::sc_in<sc_dt::sc_uint<32>> len{"len"};
    sc_core::sc_out<bool>              done_irq{"done_irq"};
    sc_core::sc_out<sc_dt::sc_uint<32>> beats_done{"beats_done"};
    sc_core::sc_out<sc_dt::sc_uint<32>> last_word{"last_word"};

    tlm_utils::tlm_quantumkeeper qk;
    uint64_t sync_count{0};
    uint64_t deferred_beats{0};

    explicit DmaQuantumMaster(sc_core::sc_module_name nm) : sc_module(nm) {
        SC_THREAD(dma_thread);
    }

    void dma_thread() {
        qk.set_global_quantum(sc_core::sc_time(40, sc_core::SC_NS));
        qk.reset();
        done_irq.write(false);
        beats_done.write(0);
        last_word.write(0);

        while (true) {
            sc_core::wait(clk.posedge_event() | rst_n.negedge_event());
            if (!rst_n.read()) {
                done_irq.write(false);
                beats_done.write(0);
                last_word.write(0);
                qk.reset();
                continue;
            }

            if (start.read()) {
                const uint32_t baddr = static_cast<uint32_t>(base_addr.read().to_uint());
                const uint32_t burst_len = static_cast<uint32_t>(len.read().to_uint());
                if (burst_len == 0) {
                    continue;
                }

                done_irq.write(false);
                beats_done.write(0);
                qk.reset();

                uint32_t final_word = 0;
                for (uint32_t i = 0; i < burst_len; ++i) {
                    const uint32_t addr = baddr + i * 4u;
                    const uint32_t wdata = 0xA5000000u + addr;
                    unsigned char buf[4] = {
                        static_cast<unsigned char>(wdata & 0xFFu),
                        static_cast<unsigned char>((wdata >> 8) & 0xFFu),
                        static_cast<unsigned char>((wdata >> 16) & 0xFFu),
                        static_cast<unsigned char>((wdata >> 24) & 0xFFu),
                    };

                    tlm::tlm_generic_payload gp;
                    gp.set_command(tlm::TLM_WRITE_COMMAND);
                    gp.set_address(addr);
                    gp.set_data_ptr(buf);
                    gp.set_data_length(4);
                    gp.set_streaming_width(4);
                    gp.set_byte_enable_ptr(nullptr);
                    gp.set_dmi_allowed(false);
                    gp.set_response_status(tlm::TLM_INCOMPLETE_RESPONSE);

                    sc_core::sc_time delay = sc_core::SC_ZERO_TIME;
                    initiator->b_transport(gp, delay);
                    if (!gp.is_response_ok()) {
                        SC_REPORT_ERROR("DMA_QUANTUM", "TLM write failed");
                        break;
                    }

                    final_word = wdata;
                    qk.inc(delay);
                    if (qk.need_sync()) {
                        ++sync_count;
                        qk.sync();
                    } else {
                        ++deferred_beats;
                    }
                }

                if (qk.get_local_time() > sc_core::SC_ZERO_TIME) {
                    ++sync_count;
                    qk.sync();
                }

                if (rst_n.read()) {
                    beats_done.write(burst_len);
                    last_word.write(final_word);
                    done_irq.write(true);
                }
            }
        }
    }
};

struct DmaQuantumSystem : sc_core::sc_module {
    DmaQuantumMaster master{"master"};
    SramTlmTarget    sram{"sram"};

    sc_core::sc_in<bool>                clk{"clk"};
    sc_core::sc_in<bool>                rst_n{"rst_n"};
    sc_core::sc_in<bool>                start{"start"};
    sc_core::sc_in<sc_dt::sc_uint<32>>  base_addr{"base_addr"};
    sc_core::sc_in<sc_dt::sc_uint<32>>  len{"len"};
    sc_core::sc_out<bool>               done_irq{"done_irq"};
    sc_core::sc_out<sc_dt::sc_uint<32>> beats_done{"beats_done"};
    sc_core::sc_out<sc_dt::sc_uint<32>> last_word{"last_word"};

    explicit DmaQuantumSystem(sc_core::sc_module_name nm) : sc_module(nm) {
        master.clk(clk);
        master.rst_n(rst_n);
        master.start(start);
        master.base_addr(base_addr);
        master.len(len);
        master.done_irq(done_irq);
        master.beats_done(beats_done);
        master.last_word(last_word);
        master.initiator.bind(sram.target);
    }
};

} // namespace svrun_sc_fixtures

#ifdef SVRUN_SC_STANDALONE_TEST
#include <iostream>

int sc_main(int, char**) {
    sc_core::sc_clock clk("clk", 10, sc_core::SC_NS, 0.5, 5, sc_core::SC_NS, true);
    sc_core::sc_signal<bool> rst_n{"rst_n"};
    sc_core::sc_signal<bool> start{"start"};
    sc_core::sc_signal<sc_dt::sc_uint<32>> base_addr{"base_addr"};
    sc_core::sc_signal<sc_dt::sc_uint<32>> len{"len"};
    sc_core::sc_signal<bool> done_irq{"done_irq"};
    sc_core::sc_signal<sc_dt::sc_uint<32>> beats_done{"beats_done"};
    sc_core::sc_signal<sc_dt::sc_uint<32>> last_word{"last_word"};

    svrun_sc_fixtures::DmaQuantumSystem sys("dma_sys");
    sys.clk(clk);
    sys.rst_n(rst_n);
    sys.start(start);
    sys.base_addr(base_addr);
    sys.len(len);
    sys.done_irq(done_irq);
    sys.beats_done(beats_done);
    sys.last_word(last_word);

    rst_n.write(false);
    start.write(false);
    base_addr.write(0);
    len.write(0);
    sc_core::sc_start(8, sc_core::SC_NS);
    if (done_irq.read() || beats_done.read().to_uint() != 0) {
        std::cerr << "FAIL: reset outputs non-zero\n";
        return 1;
    }

    // Release reset at 8ns, drive start at 10ns (posedge at 15ns)
    rst_n.write(true);
    sc_core::sc_start(2, sc_core::SC_NS); // t = 10ns
    start.write(true);
    base_addr.write(0x20);
    len.write(4);
    sc_core::sc_start(10, sc_core::SC_NS); // t = 20ns (sampled at 15ns)
    start.write(false);

    // At t = 45ns (before 40ns completion at 55ns), done_irq must still be false
    sc_core::sc_start(25, sc_core::SC_NS); // t = 45ns
    if (done_irq.read()) {
        std::cerr << "FAIL: done_irq asserted early at t=" << sc_core::sc_time_stamp() << "\n";
        return 1;
    }

    // Advance to t = 56ns (just past 55ns sync)
    sc_core::sc_start(11, sc_core::SC_NS); // t = 56ns
    if (!done_irq.read() || beats_done.read().to_uint() != 4 || last_word.read().to_uint() != 0xA500002Cu) {
        std::cerr << "FAIL: burst 1 mismatch irq=" << done_irq.read()
                  << " beats=" << beats_done.read().to_uint()
                  << " last=0x" << std::hex << last_word.read().to_uint() << std::dec << "\n";
        return 1;
    }

    // Verify quantum deferral: 3 beats deferred, 2 syncs (40ns global quantum boundary + end-of-burst tail)
    if (sys.master.deferred_beats != 3 || sys.master.sync_count != 2) {
        std::cerr << "FAIL: quantumkeeper counters deferred=" << sys.master.deferred_beats
                  << " syncs=" << sys.master.sync_count << "\n";
        return 1;
    }

    // Verify SRAM contents
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t exp = 0xA5000020u + i * 4u;
        if (sys.sram.mem[8 + i] != exp) {
            std::cerr << "FAIL: sram[" << (8 + i) << "] = 0x" << std::hex << sys.sram.mem[8 + i]
                      << " exp 0x" << exp << std::dec << "\n";
            return 1;
        }
    }

    // Second burst: 2 beats (< 40ns quantum -> final sync handles 20ns)
    sc_core::sc_start(4, sc_core::SC_NS); // t = 60ns
    start.write(true);
    base_addr.write(0x40);
    len.write(2);
    sc_core::sc_start(10, sc_core::SC_NS); // t = 70ns (sampled at 65ns)
    start.write(false);
    sc_core::sc_start(16, sc_core::SC_NS); // t = 86ns (completes at 65+20=85ns)
    if (!done_irq.read() || beats_done.read().to_uint() != 2 || last_word.read().to_uint() != 0xA5000044u) {
        std::cerr << "FAIL: burst 2 mismatch\n";
        return 1;
    }

    std::cout << "PASS dma_quantum_ref\n";
    return 0;
}
#endif // SVRUN_SC_STANDALONE_TEST

#endif // SVRUN_SC_FIXTURE_DMA_QUANTUM_REF_HPP
