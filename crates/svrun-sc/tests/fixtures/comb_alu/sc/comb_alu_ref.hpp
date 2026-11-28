#ifndef SVRUN_SC_FIXTURE_COMB_ALU_REF_HPP
#define SVRUN_SC_FIXTURE_COMB_ALU_REF_HPP

#include <cstdint>
#include <systemc>

namespace svrun_sc_fixtures {

struct CombAluRef : sc_core::sc_module {
    sc_core::sc_in<sc_dt::sc_uint<32>>  a{"a"};
    sc_core::sc_in<sc_dt::sc_uint<32>>  b{"b"};
    sc_core::sc_in<sc_dt::sc_uint<3>>   op{"op"};
    sc_core::sc_out<sc_dt::sc_uint<32>> y{"y"};
    sc_core::sc_out<bool>               zero{"zero"};

    explicit CombAluRef(sc_core::sc_module_name nm) : sc_module(nm) {
        SC_METHOD(eval);
        sensitive << a << b << op;
    }

    void eval() {
        uint32_t av = static_cast<uint32_t>(a.read());
        uint32_t bv = static_cast<uint32_t>(b.read());
        uint32_t rv = 0;
        switch (static_cast<uint32_t>(op.read())) {
            case 0: rv = av + bv; break;
            case 1: rv = av - bv; break;
            case 2: rv = av & bv; break;
            case 3: rv = av | bv; break;
            case 4: rv = av ^ bv; break;
            case 5: rv = av << (bv & 31u); break;
            case 6: rv = av >> (bv & 31u); break;
            default: rv = 0u; break;
        }
        y.write(rv);
        zero.write(rv == 0u);
    }
};

} // namespace svrun_sc_fixtures

#ifdef SVRUN_SC_STANDALONE_TEST
#include <cassert>
#include <iostream>

int sc_main(int, char**) {
    sc_core::sc_signal<sc_dt::sc_uint<32>> a{"a"}, b{"b"}, y{"y"};
    sc_core::sc_signal<sc_dt::sc_uint<3>>  op{"op"};
    sc_core::sc_signal<bool>               zero{"zero"};

    svrun_sc_fixtures::CombAluRef dut("comb_alu_ref");
    dut.a(a);
    dut.b(b);
    dut.op(op);
    dut.y(y);
    dut.zero(zero);

    a.write(15u); b.write(27u); op.write(0); // ADD
    sc_core::sc_start(1, sc_core::SC_NS);
    assert(y.read() == 42u && zero.read() == false);

    a.write(10u); b.write(10u); op.write(1); // SUB -> 0
    sc_core::sc_start(1, sc_core::SC_NS);
    assert(y.read() == 0u && zero.read() == true);

    a.write(0x1234u); b.write(0x00FFu); op.write(2); // AND
    sc_core::sc_start(1, sc_core::SC_NS);
    assert(y.read() == 0x0034u && zero.read() == false);

    a.write(0x1200u); b.write(0x0034u); op.write(3); // OR
    sc_core::sc_start(1, sc_core::SC_NS);
    assert(y.read() == 0x1234u && zero.read() == false);

    a.write(0xAA55u); b.write(0x0FF0u); op.write(4); // XOR
    sc_core::sc_start(1, sc_core::SC_NS);
    assert(y.read() == (0xAA55u ^ 0x0FF0u) && zero.read() == false);

    a.write(0x00000001u); b.write(36u); op.write(5); // SHL by (36 & 31) = 4
    sc_core::sc_start(1, sc_core::SC_NS);
    assert(y.read() == 0x00000010u && zero.read() == false);

    a.write(0x80000000u); b.write(4u); op.write(6); // SHR
    sc_core::sc_start(1, sc_core::SC_NS);
    assert(y.read() == 0x08000000u && zero.read() == false);

    a.write(99u); b.write(11u); op.write(7); // default -> 0
    sc_core::sc_start(1, sc_core::SC_NS);
    assert(y.read() == 0u && zero.read() == true);

    std::cout << "PASS comb_alu_ref_standalone\n";
    return 0;
}
#endif // SVRUN_SC_STANDALONE_TEST

#endif // SVRUN_SC_FIXTURE_COMB_ALU_REF_HPP
