#ifndef SVRUN_SC_FIXTURE_SIG_TYPES_PROBE_HPP
#define SVRUN_SC_FIXTURE_SIG_TYPES_PROBE_HPP

#include <cstdint>
#include <limits>
#include <systemc>

namespace svrun_sc_fixtures {

struct SigTypesProbe : sc_core::sc_module {
    sc_core::sc_in<bool>               in_bool{"in_bool"};
    sc_core::sc_out<bool>              out_bool{"out_bool"};
    sc_core::sc_in<sc_dt::sc_uint<1>>  in_u1{"in_u1"};
    sc_core::sc_out<sc_dt::sc_uint<1>> out_u1{"out_u1"};
    sc_core::sc_in<sc_dt::sc_uint<32>> in_u32{"in_u32"};
    sc_core::sc_out<sc_dt::sc_uint<32>> out_u32{"out_u32"};
    sc_core::sc_in<sc_dt::sc_uint<64>> in_u64{"in_u64"};
    sc_core::sc_out<sc_dt::sc_uint<64>> out_u64{"out_u64"};
    sc_core::sc_in<sc_dt::sc_int<16>>  in_i16{"in_i16"};
    sc_core::sc_out<sc_dt::sc_int<16>> out_i16{"out_i16"};
    sc_core::sc_in<sc_dt::sc_int<64>>  in_i64{"in_i64"};
    sc_core::sc_out<sc_dt::sc_int<64>> out_i64{"out_i64"};
    sc_core::sc_in<sc_dt::sc_bv<128>>  in_bv128{"in_bv128"};
    sc_core::sc_out<sc_dt::sc_bv<128>> out_bv128{"out_bv128"};
    sc_core::sc_in<sc_dt::sc_lv<72>>   in_lv72{"in_lv72"};
    sc_core::sc_out<sc_dt::sc_lv<72>>  out_lv72{"out_lv72"};
    sc_core::sc_in<sc_dt::sc_logic>    in_l{"in_l"};
    sc_core::sc_out<sc_dt::sc_logic>   out_l{"out_l"};

    explicit SigTypesProbe(sc_core::sc_module_name nm) : sc_module(nm) {
        SC_METHOD(eval);
        sensitive << in_bool << in_u1 << in_u32 << in_u64 << in_i16 << in_i64
                  << in_bv128 << in_lv72 << in_l;
    }

    void eval() {
        out_bool.write(!in_bool.read());

        sc_dt::sc_uint<1> u1_val = in_u1.read();
        out_u1.write(u1_val ^ sc_dt::sc_uint<1>(1));

        uint32_t u32_val = static_cast<uint32_t>(in_u32.read());
        out_u32.write(u32_val + 1u);

        uint64_t u64_val = static_cast<uint64_t>(in_u64.read());
        out_u64.write(u64_val ^ 0xA5A5A5A55A5A5A5AuLL);

        int16_t i16_val = static_cast<int16_t>(in_i16.read().to_int());
        out_i16.write(static_cast<int16_t>(i16_val - 3));

        int64_t i64_val = in_i64.read().to_int64();
        out_i64.write(static_cast<int64_t>(static_cast<uint64_t>(i64_val) + 7ULL));

        sc_dt::sc_bv<128> bv = in_bv128.read();
        bv.b_not();
        out_bv128.write(bv);

        out_lv72.write(in_lv72.read());
        out_l.write(in_l.read());
    }
};

} // namespace svrun_sc_fixtures

#ifdef SVRUN_SC_STANDALONE_TEST
#include <cassert>
#include <iostream>

int sc_main(int, char**) {
    sc_core::sc_signal<bool>               in_bool{"in_bool"}, out_bool{"out_bool"};
    sc_core::sc_signal<sc_dt::sc_uint<1>>  in_u1{"in_u1"}, out_u1{"out_u1"};
    sc_core::sc_signal<sc_dt::sc_uint<32>> in_u32{"in_u32"}, out_u32{"out_u32"};
    sc_core::sc_signal<sc_dt::sc_uint<64>> in_u64{"in_u64"}, out_u64{"out_u64"};
    sc_core::sc_signal<sc_dt::sc_int<16>>  in_i16{"in_i16"}, out_i16{"out_i16"};
    sc_core::sc_signal<sc_dt::sc_int<64>>  in_i64{"in_i64"}, out_i64{"out_i64"};
    sc_core::sc_signal<sc_dt::sc_bv<128>>  in_bv128{"in_bv128"}, out_bv128{"out_bv128"};
    sc_core::sc_signal<sc_dt::sc_lv<72>>   in_lv72{"in_lv72"}, out_lv72{"out_lv72"};
    sc_core::sc_signal<sc_dt::sc_logic>    in_l{"in_l"}, out_l{"out_l"};

    svrun_sc_fixtures::SigTypesProbe dut("sig_types_probe");
    dut.in_bool(in_bool);
    dut.out_bool(out_bool);
    dut.in_u1(in_u1);
    dut.out_u1(out_u1);
    dut.in_u32(in_u32);
    dut.out_u32(out_u32);
    dut.in_u64(in_u64);
    dut.out_u64(out_u64);
    dut.in_i16(in_i16);
    dut.out_i16(out_i16);
    dut.in_i64(in_i64);
    dut.out_i64(out_i64);
    dut.in_bv128(in_bv128);
    dut.out_bv128(out_bv128);
    dut.in_lv72(in_lv72);
    dut.out_lv72(out_lv72);
    dut.in_l(in_l);
    dut.out_l(out_l);

    // Vector 1: signed negative, 64-bit MSB, 128-bit pattern, 72-bit 4-state X/Z
    in_bool.write(true);
    in_u1.write(1);
    in_u32.write(0xFFFFFFFFu);
    in_u64.write(0x8000000000000001uLL);
    in_i16.write(-4);
    in_i64.write(-7);

    sc_dt::sc_bv<128> bv_in;
    bv_in.set_word(0, 0x11223344u);
    bv_in.set_word(1, 0x55667788u);
    bv_in.set_word(2, 0x99AABBCCu);
    bv_in.set_word(3, 0xDDEEFF00u);
    in_bv128.write(bv_in);

    // 72 bits -> 3 sc_digit words; top 24 bits of word 2 must clean_tail()
    // SV planar X=(val=0,xz=1), Z=(val=1,xz=1) -> SC m_ctrl=xz, m_data=val^xz
    sc_dt::sc_lv<72> lv_in;
    lv_in.set_word(0, 0x00000002u);   // bit 0: d=0,c=1 (Log_Z); bit 1: d=1,c=1 (Log_X)
    lv_in.set_cword(0, 0x00000003u);
    lv_in.set_word(1, 0xCAFEBABEu);
    lv_in.set_cword(1, 0x00000000u);
    lv_in.set_word(2, 0xFFFFFFFFu);   // intentionally dirty top bits
    lv_in.set_cword(2, 0xFFFFFF00u);
    lv_in.clean_tail();
    in_lv72.write(lv_in);
    in_l.write(sc_dt::SC_LOGIC_X);

    sc_core::sc_start(1, sc_core::SC_NS);

    assert(out_bool.read() == false);
    assert(out_u1.read() == 0);
    assert(out_u32.read() == 0u); // wraparound
    assert(out_u64.read() == (0x8000000000000001uLL ^ 0xA5A5A5A55A5A5A5AuLL));
    assert(out_i16.read().to_int() == -7);
    assert(out_i64.read().to_int64() == 0);

    sc_dt::sc_bv<128> bv_out = out_bv128.read();
    assert(bv_out.get_word(0) == ~0x11223344u);
    assert(bv_out.get_word(1) == ~0x55667788u);
    assert(bv_out.get_word(2) == ~0x99AABBCCu);
    assert(bv_out.get_word(3) == ~0xDDEEFF00u);

    sc_dt::sc_lv<72> lv_out = out_lv72.read();
    assert(lv_out.size() == 3);
    assert(lv_out.get_bit(0) == sc_dt::Log_Z);
    assert(lv_out.get_bit(1) == sc_dt::Log_X);
    assert(lv_out.get_word(1) == 0xCAFEBABEu);
    assert((lv_out.get_word(2) & 0xFFFFFF00u) == 0u);
    assert((lv_out.get_cword(2) & 0xFFFFFF00u) == 0u);
    assert(out_l.read() == sc_dt::SC_LOGIC_X);

    // Vector 2: i64::MIN + 7, bool=false, SC_LOGIC_Z
    in_bool.write(false);
    in_u1.write(0);
    in_i16.write(100);
    in_i64.write(std::numeric_limits<int64_t>::min());
    in_l.write(sc_dt::SC_LOGIC_Z);
    sc_core::sc_start(1, sc_core::SC_NS);

    assert(out_bool.read() == true);
    assert(out_u1.read() == 1);
    assert(out_i16.read().to_int() == 97);
    assert(out_i64.read().to_int64() == std::numeric_limits<int64_t>::min() + 7);
    assert(out_l.read() == sc_dt::SC_LOGIC_Z);

    // Vector 3: i64::MAX + 7 two's-complement wraparound (no signed overflow UB)
    in_i64.write(std::numeric_limits<int64_t>::max());
    sc_core::sc_start(1, sc_core::SC_NS);
    assert(out_i64.read().to_int64() == std::numeric_limits<int64_t>::min() + 6);

    std::cout << "PASS sig_types_probe_standalone\n";
    return 0;
}
#endif // SVRUN_SC_STANDALONE_TEST

#endif // SVRUN_SC_FIXTURE_SIG_TYPES_PROBE_HPP
