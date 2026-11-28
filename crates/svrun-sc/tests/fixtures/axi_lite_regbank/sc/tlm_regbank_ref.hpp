#ifndef SVRUN_SC_FIXTURE_TLM_REGBANK_REF_HPP
#define SVRUN_SC_FIXTURE_TLM_REGBANK_REF_HPP

#include <cstdint>
#include <systemc>
#include <tlm>
#include <tlm_utils/simple_initiator_socket.h>
#include <tlm_utils/simple_target_socket.h>

namespace svrun_sc_fixtures {

struct TlmRegBankTarget : sc_core::sc_module {
    tlm_utils::simple_target_socket<TlmRegBankTarget, 32> target_socket{"target_socket"};

    uint32_t ctrl_reg{0u};
    uint32_t data0_reg{0u};
    uint32_t data1_reg{0u};

    explicit TlmRegBankTarget(sc_core::sc_module_name nm) : sc_module(nm) {
        target_socket.register_b_transport(this, &TlmRegBankTarget::b_transport);
    }

    void reset_regs() {
        ctrl_reg  = 0u;
        data0_reg = 0u;
        data1_reg = 0u;
    }

    void b_transport(tlm::tlm_generic_payload& trans, sc_core::sc_time& delay) {
        (void)delay;
        uint64_t addr = trans.get_address();
        unsigned char* ptr = trans.get_data_ptr();
        unsigned int len = trans.get_data_length();
        unsigned char* be = trans.get_byte_enable_ptr();
        unsigned int be_len = trans.get_byte_enable_length();

        if (ptr == nullptr || len != 4u) {
            trans.set_response_status(tlm::TLM_BURST_ERROR_RESPONSE);
            return;
        }
        if (addr >= 0x10u || (addr & 0x3u) != 0u) {
            if (trans.get_command() == tlm::TLM_READ_COMMAND) {
                uint32_t err_val = 0xDEADBAD0u;
                for (unsigned int i = 0; i < 4u; ++i) {
                    ptr[i] = static_cast<unsigned char>((err_val >> (8u * i)) & 0xFFu);
                }
            }
            trans.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);
            return;
        }

        if (trans.get_command() == tlm::TLM_WRITE_COMMAND) {
            uint32_t wval = 0u;
            uint32_t mask = 0u;
            for (unsigned int i = 0; i < 4u; ++i) {
                bool enabled = (be == nullptr || be_len == 0u)
                                   ? true
                                   : (be[i % be_len] == TLM_BYTE_ENABLED);
                if (enabled) {
                    mask |= (0xFFu << (8u * i));
                    wval |= (static_cast<uint32_t>(ptr[i]) << (8u * i));
                }
            }
            switch (addr) {
                case 0x00u: ctrl_reg  = (ctrl_reg & ~mask) | (wval & mask); break;
                case 0x04u: break; // STATUS is read-only
                case 0x08u: data0_reg = (data0_reg & ~mask) | (wval & mask); break;
                case 0x0Cu: data1_reg = (data1_reg & ~mask) | (wval & mask); break;
                default: break;
            }
            trans.set_response_status(tlm::TLM_OK_RESPONSE);
        } else if (trans.get_command() == tlm::TLM_READ_COMMAND) {
            uint32_t rval = 0u;
            switch (addr) {
                case 0x00u: rval = ctrl_reg; break;
                case 0x04u: rval = 0x5AFE0000u | (ctrl_reg & 0x0000FFFFu); break;
                case 0x08u: rval = data0_reg; break;
                case 0x0Cu: rval = data1_reg; break;
                default: rval = 0u; break;
            }
            for (unsigned int i = 0; i < 4u; ++i) {
                ptr[i] = static_cast<unsigned char>((rval >> (8u * i)) & 0xFFu);
            }
            trans.set_response_status(tlm::TLM_OK_RESPONSE);
        } else {
            trans.set_response_status(tlm::TLM_COMMAND_ERROR_RESPONSE);
        }
    }
};

struct AxiLitePinToTlmBridge : sc_core::sc_module {
    tlm_utils::simple_initiator_socket<AxiLitePinToTlmBridge, 32> init_socket{"init_socket"};

    sc_core::sc_in<bool>               clk{"clk"};
    sc_core::sc_in<bool>               rst_n{"rst_n"};
    sc_core::sc_in<bool>               awvalid{"awvalid"};
    sc_core::sc_out<bool>              awready{"awready"};
    sc_core::sc_in<sc_dt::sc_uint<32>> awaddr{"awaddr"};
    sc_core::sc_in<bool>               wvalid{"wvalid"};
    sc_core::sc_out<bool>              wready{"wready"};
    sc_core::sc_in<sc_dt::sc_uint<32>> wdata{"wdata"};
    sc_core::sc_in<sc_dt::sc_uint<4>>  wstrb{"wstrb"};
    sc_core::sc_out<bool>              bvalid{"bvalid"};
    sc_core::sc_in<bool>               bready{"bready"};
    sc_core::sc_out<sc_dt::sc_uint<2>> bresp{"bresp"};
    sc_core::sc_in<bool>               arvalid{"arvalid"};
    sc_core::sc_out<bool>              arready{"arready"};
    sc_core::sc_in<sc_dt::sc_uint<32>> araddr{"araddr"};
    sc_core::sc_out<bool>              rvalid{"rvalid"};
    sc_core::sc_in<bool>               rready{"rready"};
    sc_core::sc_out<sc_dt::sc_uint<32>> rdata{"rdata"};
    sc_core::sc_out<sc_dt::sc_uint<2>> rresp{"rresp"};

    TlmRegBankTarget* reset_hook_target{nullptr};

    explicit AxiLitePinToTlmBridge(sc_core::sc_module_name nm) : sc_module(nm) {
        SC_METHOD(comb_ready);
        sensitive << awvalid << wvalid << bvalid << rvalid;

        SC_METHOD(seq_fsm);
        sensitive << clk.pos() << rst_n.neg();
        dont_initialize();
    }

    void comb_ready() {
        bool wr_accept = !bvalid.read() && awvalid.read() && wvalid.read();
        awready.write(wr_accept);
        wready.write(wr_accept);
        arready.write(!rvalid.read());
    }

    void seq_fsm() {
        if (!rst_n.read()) {
            bvalid.write(false);
            bresp.write(0);
            rvalid.write(false);
            rdata.write(0);
            rresp.write(0);
            if (reset_hook_target != nullptr) {
                reset_hook_target->reset_regs();
            }
            return;
        }

        // Read channel (evaluated before Write channel for IEEE 1800 NBA pre-write parity)
        if (rvalid.read() && rready.read()) {
            rvalid.write(false);
        } else if (!rvalid.read() && arvalid.read()) {
            uint32_t addr_v = static_cast<uint32_t>(araddr.read());
            unsigned char buf[4] = {0, 0, 0, 0};

            tlm::tlm_generic_payload gp;
            gp.set_command(tlm::TLM_READ_COMMAND);
            gp.set_address(addr_v);
            gp.set_data_ptr(buf);
            gp.set_data_length(4);
            gp.set_streaming_width(4);
            gp.set_byte_enable_ptr(nullptr);
            gp.set_byte_enable_length(0);
            gp.set_response_status(tlm::TLM_INCOMPLETE_RESPONSE);

            sc_core::sc_time delay = sc_core::SC_ZERO_TIME;
            init_socket->b_transport(gp, delay);

            uint32_t rval = 0u;
            for (unsigned int i = 0; i < 4u; ++i) {
                rval |= (static_cast<uint32_t>(buf[i]) << (8u * i));
            }
            rvalid.write(true);
            rdata.write(rval);
            rresp.write(gp.is_response_ok() ? 0 : 2);
        }

        // Write channel
        if (bvalid.read() && bready.read()) {
            bvalid.write(false);
        } else if (!bvalid.read() && awvalid.read() && wvalid.read()) {
            uint32_t addr_v = static_cast<uint32_t>(awaddr.read());
            uint32_t data_v = static_cast<uint32_t>(wdata.read());
            uint32_t strb_v = static_cast<uint32_t>(wstrb.read());

            unsigned char buf[4];
            unsigned char be[4];
            for (unsigned int i = 0; i < 4u; ++i) {
                buf[i] = static_cast<unsigned char>((data_v >> (8u * i)) & 0xFFu);
                be[i]  = ((strb_v & (1u << i)) != 0u) ? TLM_BYTE_ENABLED : TLM_BYTE_DISABLED;
            }

            tlm::tlm_generic_payload gp;
            gp.set_command(tlm::TLM_WRITE_COMMAND);
            gp.set_address(addr_v);
            gp.set_data_ptr(buf);
            gp.set_data_length(4);
            gp.set_streaming_width(4);
            gp.set_byte_enable_ptr(be);
            gp.set_byte_enable_length(4);
            gp.set_response_status(tlm::TLM_INCOMPLETE_RESPONSE);

            sc_core::sc_time delay = sc_core::SC_ZERO_TIME;
            init_socket->b_transport(gp, delay);

            bvalid.write(true);
            bresp.write(gp.is_response_ok() ? 0 : 2);
        }
    }
};

struct AxiLiteRegBankRef : sc_core::sc_module {
    sc_core::sc_in<bool>               clk{"clk"};
    sc_core::sc_in<bool>               rst_n{"rst_n"};
    sc_core::sc_in<bool>               awvalid{"awvalid"};
    sc_core::sc_out<bool>              awready{"awready"};
    sc_core::sc_in<sc_dt::sc_uint<32>> awaddr{"awaddr"};
    sc_core::sc_in<bool>               wvalid{"wvalid"};
    sc_core::sc_out<bool>              wready{"wready"};
    sc_core::sc_in<sc_dt::sc_uint<32>> wdata{"wdata"};
    sc_core::sc_in<sc_dt::sc_uint<4>>  wstrb{"wstrb"};
    sc_core::sc_out<bool>              bvalid{"bvalid"};
    sc_core::sc_in<bool>               bready{"bready"};
    sc_core::sc_out<sc_dt::sc_uint<2>> bresp{"bresp"};
    sc_core::sc_in<bool>               arvalid{"arvalid"};
    sc_core::sc_out<bool>              arready{"arready"};
    sc_core::sc_in<sc_dt::sc_uint<32>> araddr{"araddr"};
    sc_core::sc_out<bool>              rvalid{"rvalid"};
    sc_core::sc_in<bool>               rready{"rready"};
    sc_core::sc_out<sc_dt::sc_uint<32>> rdata{"rdata"};
    sc_core::sc_out<sc_dt::sc_uint<2>> rresp{"rresp"};

    AxiLitePinToTlmBridge bridge{"bridge"};
    TlmRegBankTarget      target{"target"};

    explicit AxiLiteRegBankRef(sc_core::sc_module_name nm) : sc_module(nm) {
        bridge.reset_hook_target = &target;
        bridge.init_socket.bind(target.target_socket);

        bridge.clk(clk);
        bridge.rst_n(rst_n);
        bridge.awvalid(awvalid);
        bridge.awready(awready);
        bridge.awaddr(awaddr);
        bridge.wvalid(wvalid);
        bridge.wready(wready);
        bridge.wdata(wdata);
        bridge.wstrb(wstrb);
        bridge.bvalid(bvalid);
        bridge.bready(bready);
        bridge.bresp(bresp);
        bridge.arvalid(arvalid);
        bridge.arready(arready);
        bridge.araddr(araddr);
        bridge.rvalid(rvalid);
        bridge.rready(rready);
        bridge.rdata(rdata);
        bridge.rresp(rresp);
    }
};

} // namespace svrun_sc_fixtures

#ifdef SVRUN_SC_STANDALONE_TEST
#include <cassert>
#include <iostream>

int sc_main(int, char**) {
    sc_core::sc_clock                  clk{"clk", 10, sc_core::SC_NS, 0.5, 5, sc_core::SC_NS, true};
    sc_core::sc_signal<bool>           rst_n{"rst_n"};
    sc_core::sc_signal<bool>           awvalid{"awvalid"}, awready{"awready"};
    sc_core::sc_signal<sc_dt::sc_uint<32>> awaddr{"awaddr"};
    sc_core::sc_signal<bool>           wvalid{"wvalid"}, wready{"wready"};
    sc_core::sc_signal<sc_dt::sc_uint<32>> wdata{"wdata"};
    sc_core::sc_signal<sc_dt::sc_uint<4>>  wstrb{"wstrb"};
    sc_core::sc_signal<bool>           bvalid{"bvalid"}, bready{"bready"};
    sc_core::sc_signal<sc_dt::sc_uint<2>>  bresp{"bresp"};
    sc_core::sc_signal<bool>           arvalid{"arvalid"}, arready{"arready"};
    sc_core::sc_signal<sc_dt::sc_uint<32>> araddr{"araddr"};
    sc_core::sc_signal<bool>           rvalid{"rvalid"}, rready{"rready"};
    sc_core::sc_signal<sc_dt::sc_uint<32>> rdata{"rdata"};
    sc_core::sc_signal<sc_dt::sc_uint<2>>  rresp{"rresp"};

    svrun_sc_fixtures::AxiLiteRegBankRef dut("axi_lite_regbank_ref");
    dut.clk(clk);
    dut.rst_n(rst_n);
    dut.awvalid(awvalid);
    dut.awready(awready);
    dut.awaddr(awaddr);
    dut.wvalid(wvalid);
    dut.wready(wready);
    dut.wdata(wdata);
    dut.wstrb(wstrb);
    dut.bvalid(bvalid);
    dut.bready(bready);
    dut.bresp(bresp);
    dut.arvalid(arvalid);
    dut.arready(arready);
    dut.araddr(araddr);
    dut.rvalid(rvalid);
    dut.rready(rready);
    dut.rdata(rdata);
    dut.rresp(rresp);

    rst_n.write(true);
    awvalid.write(false); wvalid.write(false); bready.write(true);
    arvalid.write(false); rready.write(true);
    awaddr.write(0); wdata.write(0); wstrb.write(0); araddr.write(0);
    sc_core::sc_start(sc_core::SC_ZERO_TIME);

    rst_n.write(false);
    sc_core::sc_start(2, sc_core::SC_NS);
    assert(bvalid.read() == false && rvalid.read() == false);

    rst_n.write(true);
    sc_core::sc_start(8, sc_core::SC_NS); // settle at t=10ns (negedge)

    auto do_write = [&](uint32_t addr, uint32_t val, uint32_t strb, uint32_t exp_resp) {
        awvalid.write(true); wvalid.write(true);
        awaddr.write(addr); wdata.write(val); wstrb.write(strb);
        sc_core::sc_start(10, sc_core::SC_NS);
        assert(bvalid.read() == true && bresp.read() == exp_resp);
        awvalid.write(false); wvalid.write(false);
        sc_core::sc_start(10, sc_core::SC_NS);
        assert(bvalid.read() == false);
    };

    auto do_read = [&](uint32_t addr, uint32_t exp_val, uint32_t exp_resp) {
        arvalid.write(true); araddr.write(addr);
        sc_core::sc_start(10, sc_core::SC_NS);
        assert(rvalid.read() == true && rresp.read() == exp_resp && rdata.read() == exp_val);
        arvalid.write(false);
        sc_core::sc_start(10, sc_core::SC_NS);
        assert(rvalid.read() == false);
    };

    // Write CTRL=0x00001234, verify STATUS RO and readback
    do_write(0x00u, 0x00001234u, 0xFu, 0u);
    do_write(0x04u, 0xFFFFFFFFu, 0xFu, 0u); // STATUS RO ignored
    do_read(0x00u, 0x00001234u, 0u);
    do_read(0x04u, 0x5AFE1234u, 0u);

    // Partial WSTRB on DATA0 and DATA1 (verifies no aliasing and byte enables)
    do_write(0x08u, 0xAABBCCDDu, 0xFu, 0u);
    do_write(0x08u, 0x11223344u, 0x5u, 0u); // bytes 0,2 -> 0xAA22CC44
    do_write(0x0Cu, 0xDEADBEEFu, 0xFu, 0u);
    do_read(0x08u, 0xAA22CC44u, 0u);
    do_read(0x0Cu, 0xDEADBEEFu, 0u);

    // Invalid address -> SLVERR (TLM_ADDRESS_ERROR_RESPONSE -> resp=2)
    do_write(0x20u, 0x12345678u, 0xFu, 2u);
    do_read(0x20u, 0xDEADBAD0u, 2u);

    // Simultaneous read + write to DATA0 (0x08) on same posedge returns pre-write value (NBA parity)
    do_write(0x08u, 0x11112222u, 0xFu, 0u);
    awvalid.write(true); wvalid.write(true);
    awaddr.write(0x08u); wdata.write(0xAAAABBBBu); wstrb.write(0xFu);
    arvalid.write(true); araddr.write(0x08u);
    sc_core::sc_start(10, sc_core::SC_NS);
    assert(bvalid.read() == true && bresp.read() == 0u);
    assert(rvalid.read() == true && rresp.read() == 0u && rdata.read() == 0x11112222u);
    awvalid.write(false); wvalid.write(false); arvalid.write(false);
    sc_core::sc_start(10, sc_core::SC_NS);
    assert(bvalid.read() == false && rvalid.read() == false);
    do_read(0x08u, 0xAAAABBBBu, 0u);

    std::cout << "PASS tlm_regbank_ref_standalone\n";
    return 0;
}
#endif // SVRUN_SC_STANDALONE_TEST

#endif // SVRUN_SC_FIXTURE_TLM_REGBANK_REF_HPP
