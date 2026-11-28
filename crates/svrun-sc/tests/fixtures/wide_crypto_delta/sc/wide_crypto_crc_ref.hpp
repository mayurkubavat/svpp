#ifndef SVRUN_SC_FIXTURE_WIDE_CRYPTO_CRC_REF_HPP
#define SVRUN_SC_FIXTURE_WIDE_CRYPTO_CRC_REF_HPP

#include <cstdint>
#include <systemc>

namespace svrun_sc_fixtures {

inline sc_dt::sc_lv<128> make_lv128_from_words(uint32_t w3, uint32_t w2, uint32_t w1, uint32_t w0) {
    sc_dt::sc_lv<128> v(0);
    v.set_word(0, w0);
    v.set_word(1, w1);
    v.set_word(2, w2);
    v.set_word(3, w3);
    v.set_cword(0, 0);
    v.set_cword(1, 0);
    v.set_cword(2, 0);
    v.set_cword(3, 0);
    v.clean_tail();
    return v;
}

inline sc_dt::sc_bv<128> make_bv128_from_words(uint32_t w3, uint32_t w2, uint32_t w1, uint32_t w0) {
    sc_dt::sc_bv<128> v(0);
    v.set_word(0, w0);
    v.set_word(1, w1);
    v.set_word(2, w2);
    v.set_word(3, w3);
    v.clean_tail();
    return v;
}

struct WideCryptoCrcRef : sc_core::sc_module {
    sc_core::sc_in<bool>                 clk{"clk"};
    sc_core::sc_in<bool>                 rst_n{"rst_n"};
    sc_core::sc_in<bool>                 valid_in{"valid_in"};
    sc_core::sc_in<sc_dt::sc_lv<128>>    data_in{"data_in"};
    sc_core::sc_in<sc_dt::sc_bv<128>>    key_in{"key_in"};
    sc_core::sc_out<sc_dt::sc_lv<128>>   digest_out{"digest_out"};
    sc_core::sc_out<bool>                delta_ack{"delta_ack"};

    sc_core::sc_signal<sc_dt::sc_lv<128>> s0{"s0"};
    sc_core::sc_signal<sc_dt::sc_lv<128>> s1{"s1"};
    sc_core::sc_signal<sc_dt::sc_lv<128>> s2{"s2"};
    sc_core::sc_signal<bool>              d0{"d0"};
    sc_core::sc_signal<bool>              d1{"d1"};

    explicit WideCryptoCrcRef(sc_core::sc_module_name nm) : sc_module(nm) {
        SC_METHOD(comb_stage0);
        sensitive << data_in << key_in << valid_in;

        SC_METHOD(comb_stage1);
        sensitive << s0 << d0;

        SC_METHOD(comb_stage2);
        sensitive << s1 << d1;

        SC_METHOD(seq_digest);
        sensitive << clk.pos() << rst_n.neg();
    }

    void comb_stage0() {
        const sc_dt::sc_lv<128> key_lv = key_in.read();
        s0.write(data_in.read() ^ key_lv);
        d0.write(valid_in.read());
    }

    void comb_stage1() {
        const sc_dt::sc_lv<128> s0_v = s0.read();
        sc_dt::sc_lv<128> rot(0);
        for (int i = 0; i < 128; ++i) {
            rot[i] = s0_v[(i + 128 - 13) % 128];
        }
        const sc_dt::sc_lv<128> rconst = make_lv128_from_words(
            0x9E3779B9u, 0x7F4A7C15u, 0xF39CC060u, 0x5CEDC834u);
        s1.write(rot ^ rconst);
        d1.write(d0.read());
    }

    void comb_stage2() {
        const sc_dt::sc_lv<128> s1_v = s1.read();
        const sc_dt::sc_lv<32> lane0 = s1_v.range(31, 0);
        const sc_dt::sc_lv<32> lane1 = s1_v.range(63, 32);
        const sc_dt::sc_lv<32> lane2 = s1_v.range(95, 64);
        const sc_dt::sc_lv<32> lane3 = s1_v.range(127, 96);

        sc_dt::sc_lv<32> mask32(0);
        mask32.set_word(0, 0xA5A55A5Au);
        mask32.set_cword(0, 0);

        sc_dt::sc_lv<128> s2_v(0);
        s2_v.range(31, 0)   = lane0 ^ mask32;
        s2_v.range(63, 32)  = lane1 ^ lane2;
        s2_v.range(95, 64)  = lane2 ^ lane3;
        s2_v.range(127, 96) = lane3 ^ lane0;

        s2.write(s2_v);
        delta_ack.write(d1.read());
    }

    void seq_digest() {
        if (!rst_n.read()) {
            digest_out.write(sc_dt::sc_lv<128>(0));
        } else if (d1.read()) {
            digest_out.write(s2.read());
        }
    }
};

} // namespace svrun_sc_fixtures

#ifdef SVRUN_SC_STANDALONE_TEST
#include <iostream>

static sc_dt::sc_lv<128> expected_ref_comb(const sc_dt::sc_lv<128>& d, const sc_dt::sc_bv<128>& k) {
    const sc_dt::sc_lv<128> s0 = d ^ sc_dt::sc_lv<128>(k);
    sc_dt::sc_lv<128> rot(0);
    for (int i = 0; i < 128; ++i) {
        rot[i] = s0[(i + 128 - 13) % 128];
    }
    const sc_dt::sc_lv<128> rconst = svrun_sc_fixtures::make_lv128_from_words(
        0x9E3779B9u, 0x7F4A7C15u, 0xF39CC060u, 0x5CEDC834u);
    const sc_dt::sc_lv<128> s1 = rot ^ rconst;
    sc_dt::sc_lv<32> mask32(0);
    mask32.set_word(0, 0xA5A55A5Au);
    mask32.set_cword(0, 0);

    const sc_dt::sc_lv<32> l0 = s1.range(31, 0);
    const sc_dt::sc_lv<32> l1 = s1.range(63, 32);
    const sc_dt::sc_lv<32> l2 = s1.range(95, 64);
    const sc_dt::sc_lv<32> l3 = s1.range(127, 96);

    sc_dt::sc_lv<128> out(0);
    out.range(31, 0)   = l0 ^ mask32;
    out.range(63, 32)  = l1 ^ l2;
    out.range(95, 64)  = l2 ^ l3;
    out.range(127, 96) = l3 ^ l0;
    return out;
}

int sc_main(int, char**) {
    sc_core::sc_clock clk("clk", 10, sc_core::SC_NS, 0.5, 5, sc_core::SC_NS, true);
    sc_core::sc_signal<bool> rst_n{"rst_n"};
    sc_core::sc_signal<bool> valid_in{"valid_in"};
    sc_core::sc_signal<sc_dt::sc_lv<128>> data_in{"data_in"};
    sc_core::sc_signal<sc_dt::sc_bv<128>> key_in{"key_in"};
    sc_core::sc_signal<sc_dt::sc_lv<128>> digest_out{"digest_out"};
    sc_core::sc_signal<bool> delta_ack{"delta_ack"};

    svrun_sc_fixtures::WideCryptoCrcRef dut("wide_crypto_crc_ref");
    dut.clk(clk);
    dut.rst_n(rst_n);
    dut.valid_in(valid_in);
    dut.data_in(data_in);
    dut.key_in(key_in);
    dut.digest_out(digest_out);
    dut.delta_ack(delta_ack);

    rst_n.write(false);
    valid_in.write(false);
    data_in.write(sc_dt::sc_lv<128>(0));
    key_in.write(sc_dt::sc_bv<128>(0));
    sc_core::sc_start(8, sc_core::SC_NS); // t = 8ns
    if (digest_out.read() != sc_dt::sc_lv<128>(0) || delta_ack.read()) {
        std::cerr << "FAIL: reset state non-zero\n";
        return 1;
    }

    rst_n.write(true);
    sc_core::sc_start(2, sc_core::SC_NS); // t = 10ns (negedge)

    // Vector 1: all 4 u32 words active
    const sc_dt::sc_lv<128> d1 = svrun_sc_fixtures::make_lv128_from_words(
        0x11223344u, 0x55667788u, 0x99AABBCCu, 0xDDEEFF00u);
    const sc_dt::sc_bv<128> k1 = svrun_sc_fixtures::make_bv128_from_words(
        0xCAFEBABEu, 0xDEAD10CCu, 0x01234567u, 0x89ABCDEFu);
    valid_in.write(true);
    data_in.write(d1);
    key_in.write(k1);

    // Check 3-delta combinational cascade: valid_in -> d0 -> d1 -> delta_ack (4 delta updates total)
    for (int d = 0; d < 3; ++d) {
        sc_core::sc_start(sc_core::SC_ZERO_TIME);
        if (delta_ack.read()) {
            std::cerr << "FAIL: delta_ack asserted too early at delta " << (d + 1) << "\n";
            return 1;
        }
    }
    sc_core::sc_start(sc_core::SC_ZERO_TIME);
    if (!delta_ack.read()) {
        std::cerr << "FAIL: delta_ack did not converge after 4 SC_ZERO_TIME deltas\n";
        return 1;
    }

    sc_core::sc_start(10, sc_core::SC_NS); // t = 20ns (posedge at 15ns)
    const sc_dt::sc_lv<128> exp1 = expected_ref_comb(d1, k1);
    if (digest_out.read() != exp1) {
        std::cerr << "FAIL: vector 1 digest mismatch\n";
        return 1;
    }
    // Explicitly check MSB word [127:96]
    if (digest_out.read().get_word(3) != exp1.get_word(3) ||
        digest_out.read().get_word(0) != exp1.get_word(0)) {
        std::cerr << "FAIL: vector 1 word check mismatch\n";
        return 1;
    }

    // Vector 2: 4-state X bit in word 3 (bit 127 = X) propagates cleanly in sc_lv<128>
    sc_dt::sc_lv<128> d2 = svrun_sc_fixtures::make_lv128_from_words(
        0x80000000u, 0x00000000u, 0x00000000u, 0x00000001u);
    d2.set_bit(127, sc_dt::Log_X);
    data_in.write(d2);
    sc_core::sc_start(10, sc_core::SC_NS); // t = 30ns
    if (digest_out.read().get_cword(0) == 0 && digest_out.read().get_cword(3) == 0) {
        std::cerr << "FAIL: expected X propagation in sc_lv<128> digest_out\n";
        return 1;
    }

    std::cout << "PASS wide_crypto_crc_ref\n";
    return 0;
}
#endif // SVRUN_SC_STANDALONE_TEST

#endif // SVRUN_SC_FIXTURE_WIDE_CRYPTO_CRC_REF_HPP
