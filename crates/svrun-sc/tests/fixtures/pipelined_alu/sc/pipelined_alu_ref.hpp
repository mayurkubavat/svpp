#ifndef SVRUN_SC_FIXTURE_PIPELINED_ALU_REF_HPP
#define SVRUN_SC_FIXTURE_PIPELINED_ALU_REF_HPP

#include <cstdint>
#include <limits>
#include <systemc>
#include <utility>

namespace svrun_sc_fixtures {

struct PipelinedAluRef : sc_core::sc_module {
    sc_core::sc_in<bool>                 clk{"clk"};
    sc_core::sc_in<bool>                 rst_n{"rst_n"};
    sc_core::sc_in<bool>                 valid_in{"valid_in"};
    sc_core::sc_in<sc_dt::sc_uint<3>>    op{"op"};
    sc_core::sc_in<sc_dt::sc_int<32>>    a{"a"};
    sc_core::sc_in<sc_dt::sc_int<32>>    b{"b"};
    sc_core::sc_out<bool>                valid_out{"valid_out"};
    sc_core::sc_out<sc_dt::sc_int<64>>   res{"res"};
    sc_core::sc_out<bool>                ovf{"ovf"};

    // Stage 1 pipeline registers
    bool     s1_valid{false};
    uint8_t  s1_op{0};
    int32_t  s1_a{0};
    int32_t  s1_b{0};

    explicit PipelinedAluRef(sc_core::sc_module_name nm) : sc_module(nm) {
        SC_METHOD(seq);
        sensitive << clk.pos() << rst_n.neg();
    }

    static std::pair<int64_t, bool> compute_alu(uint8_t alu_op, int32_t av, int32_t bv) {
        const int64_t a64 = static_cast<int64_t>(av);
        const int64_t b64 = static_cast<int64_t>(bv);
        int64_t result = 0;
        bool overflow = false;

        switch (alu_op) {
            case 0: { // ADD
                result = a64 + b64;
                const bool sa = (av < 0);
                const bool sb = (bv < 0);
                const bool sr = (static_cast<int32_t>(result) < 0);
                overflow = (sa == sb) && (sr != sa);
                break;
            }
            case 1: { // SUB
                result = a64 - b64;
                const bool sa = (av < 0);
                const bool sb = (bv < 0);
                const bool sr = (static_cast<int32_t>(result) < 0);
                overflow = (sa != sb) && (sr != sa);
                break;
            }
            case 2: { // MUL
                result = a64 * b64;
                const int64_t sext32 = static_cast<int64_t>(static_cast<int32_t>(result));
                overflow = (result != sext32);
                break;
            }
            case 3: { // XOR
                result = a64 ^ b64;
                overflow = false;
                break;
            }
            case 4: { // SLT
                result = (a64 < b64) ? 1 : 0;
                overflow = false;
                break;
            }
            default: {
                result = 0;
                overflow = false;
                break;
            }
        }
        return {result, overflow};
    }

    void seq() {
        if (!rst_n.read()) {
            s1_valid = false;
            s1_op = 0;
            s1_a = 0;
            s1_b = 0;
            valid_out.write(false);
            res.write(0);
            ovf.write(false);
        } else {
            // Stage 2: consume previously latched Stage 1 values
            if (s1_valid) {
                auto [r, o] = compute_alu(s1_op, s1_a, s1_b);
                valid_out.write(true);
                res.write(static_cast<sc_dt::int64>(r));
                ovf.write(o);
            } else {
                valid_out.write(false);
                res.write(0);
                ovf.write(false);
            }

            // Stage 1: latch current inputs
            s1_valid = valid_in.read();
            s1_op = static_cast<uint8_t>(op.read().to_uint());
            s1_a = static_cast<int32_t>(a.read().to_int());
            s1_b = static_cast<int32_t>(b.read().to_int());
        }
    }
};

} // namespace svrun_sc_fixtures

#ifdef SVRUN_SC_STANDALONE_TEST
#include <iostream>
#include <vector>

struct AluVec {
    bool valid_in;
    uint8_t op;
    int32_t a;
    int32_t b;
};

int sc_main(int, char**) {
    sc_core::sc_clock clk("clk", 10, sc_core::SC_NS, 0.5, 5, sc_core::SC_NS, true);
    sc_core::sc_signal<bool> rst_n{"rst_n"};
    sc_core::sc_signal<bool> valid_in{"valid_in"};
    sc_core::sc_signal<sc_dt::sc_uint<3>> op{"op"};
    sc_core::sc_signal<sc_dt::sc_int<32>> a{"a"};
    sc_core::sc_signal<sc_dt::sc_int<32>> b{"b"};
    sc_core::sc_signal<bool> valid_out{"valid_out"};
    sc_core::sc_signal<sc_dt::sc_int<64>> res{"res"};
    sc_core::sc_signal<bool> ovf{"ovf"};

    svrun_sc_fixtures::PipelinedAluRef dut("pipelined_alu_ref");
    dut.clk(clk);
    dut.rst_n(rst_n);
    dut.valid_in(valid_in);
    dut.op(op);
    dut.a(a);
    dut.b(b);
    dut.valid_out(valid_out);
    dut.res(res);
    dut.ovf(ovf);

    rst_n.write(false);
    valid_in.write(false);
    op.write(0);
    a.write(0);
    b.write(0);

    sc_core::sc_start(12, sc_core::SC_NS); // includes posedge at 5ns in reset
    if (valid_out.read() || res.read().to_int64() != 0 || ovf.read()) {
        std::cerr << "FAIL: reset outputs non-zero\n";
        return 1;
    }

    rst_n.write(true);

    const int32_t i32_min = std::numeric_limits<int32_t>::min();
    const int32_t i32_max = std::numeric_limits<int32_t>::max();
    const std::vector<AluVec> vecs = {
        {true,  0, 15, 27},
        {true,  1, 10, 25},
        {false, 0, 0, 0},
        {true,  2, i32_min, -1},
        {true,  2, i32_max, i32_max},
        {true,  0, i32_max, 1},
        {true,  1, i32_min, 1},
        {true,  3, -1, 0x0F0F0F0F},
        {true,  4, -100, 50},
        {true,  4, 50, -100},
        {false, 0, 0, 0},
        {false, 0, 0, 0},
    };

    bool exp_s1_valid = false;
    uint8_t exp_s1_op = 0;
    int32_t exp_s1_a = 0;
    int32_t exp_s1_b = 0;

    for (size_t i = 0; i < vecs.size(); ++i) {
        valid_in.write(vecs[i].valid_in);
        op.write(vecs[i].op);
        a.write(vecs[i].a);
        b.write(vecs[i].b);

        // Advance 10ns (crosses posedge at +3ns, settles before next negedge)
        sc_core::sc_start(10, sc_core::SC_NS);

        bool exp_vout = exp_s1_valid;
        int64_t exp_res = 0;
        bool exp_ovf = false;
        if (exp_s1_valid) {
            auto [r, o] = svrun_sc_fixtures::PipelinedAluRef::compute_alu(exp_s1_op, exp_s1_a, exp_s1_b);
            exp_res = r;
            exp_ovf = o;
        }
        if (valid_out.read() != exp_vout || res.read().to_int64() != exp_res || ovf.read() != exp_ovf) {
            std::cerr << "FAIL at cycle " << i
                      << " got valid=" << valid_out.read() << " res=" << res.read().to_int64()
                      << " ovf=" << ovf.read()
                      << " exp valid=" << exp_vout << " res=" << exp_res << " ovf=" << exp_ovf << "\n";
            return 1;
        }

        exp_s1_valid = vecs[i].valid_in;
        exp_s1_op = vecs[i].op;
        exp_s1_a = vecs[i].a;
        exp_s1_b = vecs[i].b;
    }

    std::cout << "PASS pipelined_alu_ref\n";
    return 0;
}
#endif // SVRUN_SC_STANDALONE_TEST

#endif // SVRUN_SC_FIXTURE_PIPELINED_ALU_REF_HPP
