/// @file svl_sc_accellera_test.cpp
/// @brief Zero-FFI native in-process Accellera SystemC 3.0 + TLM-2.0 co-simulation test.
///
/// Directly instantiates real Accellera `sc_core::sc_module` fixtures from
/// `tests/fixtures/systemc/comb_alu/sc/comb_alu_ref.hpp` and
/// `tests/fixtures/systemc/dma_quantum_tlm/sc/dma_quantum_ref.hpp` alongside
/// `svl::sim::Kernel` in the SAME C++ process with zero `extern "C"` FFI!

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "comb_alu_ref.hpp"
#include "dma_quantum_ref.hpp"
#include "svl/frontend/lower.hpp"
#include "svl/sc/cosim.hpp"

namespace {

class AccelleraCombAluAdapter final : public svl::sc::ScModelAdapter {
 public:
  explicit AccelleraCombAluAdapter(const char* name) : dut_(name) {
    dut_.a(sig_a_);
    dut_.b(sig_b_);
    dut_.op(sig_op_);
    dut_.y(sig_y_);
    dut_.zero(sig_zero_);
  }

  void WritePort(std::string_view sc_port, const svl::Logic4& value) override {
    const uint32_t v = static_cast<uint32_t>(value.ToU64().value_or(0));
    if (sc_port == "a") {
      sig_a_.write(v);
    } else if (sc_port == "b") {
      sig_b_.write(v);
    } else if (sc_port == "op") {
      sig_op_.write(v & 7u);
    }
  }

  void AdvanceTo(uint64_t target_time) override {
    // Advance Accellera SystemC 3.0 kernel in-process (delta cycle + time step)!
    const uint64_t cur_ns = static_cast<uint64_t>(sc_core::sc_time_stamp().value() / 1000u);
    const uint64_t dt = (target_time > cur_ns) ? (target_time - cur_ns) : 0u;
    sc_core::sc_start(static_cast<double>(dt), sc_core::SC_NS);
    sc_core::sc_start(sc_core::SC_ZERO_TIME);
  }

  std::optional<svl::Logic4> ReadPort(std::string_view sc_port) const override {
    if (sc_port == "y") {
      return svl::Logic4::FromU64(32, static_cast<uint32_t>(sig_y_.read()), false);
    }
    if (sc_port == "zero") {
      return svl::Logic4::FromU64(1, sig_zero_.read() ? 1u : 0u, false);
    }
    return std::nullopt;
  }

 private:
  sc_core::sc_signal<sc_dt::sc_uint<32>> sig_a_{"a"};
  sc_core::sc_signal<sc_dt::sc_uint<32>> sig_b_{"b"};
  sc_core::sc_signal<sc_dt::sc_uint<3>> sig_op_{"op"};
  sc_core::sc_signal<sc_dt::sc_uint<32>> sig_y_{"y"};
  sc_core::sc_signal<bool> sig_zero_{"zero"};
  svl_sc_fixtures::CombAluRef dut_;
};

struct DummyTlmInitiator : sc_core::sc_module {
  tlm_utils::simple_initiator_socket<DummyTlmInitiator, 32> initiator{"initiator"};
  explicit DummyTlmInitiator(sc_core::sc_module_name nm) : sc_module(nm) {}
};

}  // namespace

int sc_main(int /*argc*/, char** /*argv*/) {
  // 1. Instantiate real Accellera SystemC 3.0 `CombAluRef` + bound TLM-2.0 `SramTlmTarget`.
  AccelleraCombAluAdapter sc_alu("comb_alu_ref");
  svl_sc_fixtures::SramTlmTarget sram("sram_target");
  DummyTlmInitiator tlm_init("tlm_init");
  tlm_init.initiator.bind(sram.target);

  // 2. Compile real SystemVerilog RTL fixture `comb_alu_dut.sv` + driver wrapper.
  const std::filesystem::path dut_path =
      std::filesystem::path(SVL_SOURCE_DIR) / "tests/fixtures/systemc/comb_alu/rtl/comb_alu_dut.sv";
  const std::string tb_sv = R"sv(
    module tb;
      logic [31:0] a, b, y;
      logic [2:0]  op;
      logic        zero;
      comb_alu_dut u_dut(.a(a), .b(b), .op(op), .y(y), .zero(zero));
      initial begin
        a = 32'd15; b = 32'd27; op = 3'd0; #5;
        a = 32'd100; b = 32'd42; op = 3'd1; #5;
        a = 32'h00FF; b = 32'h0F0F; op = 3'd4; #5;
        $finish;
      end
    endmodule
  )sv";

  // Write temporary TB wrapper next to temp dir and compile together with real RTL fixture.
  const std::filesystem::path tb_path =
      std::filesystem::temp_directory_path() / "svl_sc_accellera_tb.sv";
  {
    std::ofstream out(tb_path);
    out << tb_sv;
  }
  auto design = svl::frontend::CompileFiles({dut_path, tb_path});
  std::filesystem::remove(tb_path);
  if (!design.has_value()) {
    std::cerr << "compile failed: " << design.error().Format() << "\n";
    return 1;
  }

  const std::vector<svl::sc::PortBinding> bindings = {
      {.sv_path = "tb.a", .sc_port = "a", .width = 32, .sv_to_sc = true, .sc_is_2state = true},
      {.sv_path = "tb.b", .sc_port = "b", .width = 32, .sv_to_sc = true, .sc_is_2state = true},
      {.sv_path = "tb.op", .sc_port = "op", .width = 3, .sv_to_sc = true, .sc_is_2state = true},
      {.sv_path = "tb.y", .sc_port = "y", .width = 32, .sv_to_sc = false, .sc_is_2state = true},
      {.sv_path = "tb.zero",
       .sc_port = "zero",
       .width = 1,
       .sv_to_sc = false,
       .sc_is_2state = true},
  };

  svl::sc::CosimCoordinator coord(*design, sc_alu, bindings);
  auto report = coord.Run();
  if (!report.has_value()) {
    std::cerr << "cosim failed: " << report.error().Format() << "\n";
    return 1;
  }
  if (!report->equivalent) {
    std::cerr << "expected equivalence, got: " << report->diff_packet.summary << "\n";
    return 1;
  }

  // 3. Exercise real Accellera TLM-2.0 `b_transport` through the bound initiator->target socket!
  tlm::tlm_generic_payload gp;
  unsigned char wdata[4] = {0x78, 0x56, 0x34, 0x12};
  gp.set_command(tlm::TLM_WRITE_COMMAND);
  gp.set_address(0x10);
  gp.set_data_ptr(wdata);
  gp.set_data_length(4);
  sc_core::sc_time delay = sc_core::SC_ZERO_TIME;
  tlm_init.initiator->b_transport(gp, delay);
  assert(gp.get_response_status() == tlm::TLM_OK_RESPONSE);
  assert(sram.mem[4] == 0x12345678u);
  assert(delay == sc_core::sc_time(10, sc_core::SC_NS));

  std::cout << "Accellera SystemC 3.0 + TLM-2.0 zero-FFI lockstep co-sim PASSED (end_time="
            << report->end_time << ", tlm_txns=" << sram.txn_count << ")\n";
  return 0;
}
