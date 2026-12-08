#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <systemc-ams>
#include <vector>

#include "svpp/ams/sca_adapter.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sc/cosim.hpp"

// Continuous-time IEEE 1666.1 SystemC-AMS ELN RC low-pass filter (R = 1 kOhm, C = 10 pF => tau = 10
// ns). Analytical step response for Vin = 1.0 V applied at t = 0: Vout(t) = 1.0 - exp(-t / 10 ns).
SC_MODULE(RcLowpassEln) {
  sc_core::sc_in<double> vin{"vin"};
  sc_core::sc_out<double> vout{"vout"};

  sca_eln::sca_de::sca_vsource vsrc{"vsrc"};
  sca_eln::sca_r r1{"r1", 1.0e3};
  sca_eln::sca_c c1{"c1", 1.0e-11};
  sca_eln::sca_de::sca_vsink vsink{"vsink"};

  sca_eln::sca_node n_in{"n_in"};
  sca_eln::sca_node n_out{"n_out"};
  sca_eln::sca_node_ref gnd{"gnd"};

  SC_CTOR(RcLowpassEln) {
    vsrc.inp(vin);
    vsrc.p(n_in);
    vsrc.n(gnd);
    vsrc.set_timestep(1.0, sc_core::SC_NS);

    r1.p(n_in);
    r1.n(n_out);

    c1.p(n_out);
    c1.n(gnd);

    vsink.p(n_out);
    vsink.n(gnd);
    vsink.outp(vout);
  }
};

int sc_main(int /*argc*/, char* /*argv*/[]) {
  sc_core::sc_set_time_resolution(1.0, sc_core::SC_PS);

  sc_core::sc_signal<double> sig_vin{"sig_vin"};
  sc_core::sc_signal<double> sig_vout{"sig_vout"};
  sig_vin.write(1.0);

  RcLowpassEln rc_filter{"rc_filter"};
  rc_filter.vin(sig_vin);
  rc_filter.vout(sig_vout);

  const std::string sv_src = R"sv(
`timescale 1ns/1ps
module top;
  real vin;
  real vout;
  int step;
  initial begin
    vin = 1.0;
    for (step = 0; step < 60; step = step + 1) begin
      #0.5;
    end
    $finish;
  end
endmodule
)sv";

  auto design = svpp::frontend::CompileString("rc_cosim_tb.sv", sv_src);
  if (!design.has_value()) {
    std::fprintf(stderr, "svpp_ams_accellera_test: compile error: %s\n",
                 design.error().message.c_str());
    return EXIT_FAILURE;
  }

  svpp::ams::ScaCosimAdapter adapter =
      svpp::ams::ScaCosimAdapter::FromTimescaleExp(design->timescale.precision_exp);
  adapter.BindRealInput("vin", sig_vin);
  adapter.BindRealOutput("vout", sig_vout);

  std::vector<svpp::sc::PortBinding> bindings = {
      {.sv_path = "top.vin", .sc_port = "vin", .width = 64, .sv_to_sc = true, .is_real = true},
      {.sv_path = "top.vout",
       .sc_port = "vout",
       .width = 64,
       .sv_to_sc = false,
       .drive_sv = true,
       .is_real = true},
  };

  svpp::sc::CosimCoordinator coord(*design, adapter, std::move(bindings));
  auto report = coord.Run();
  if (!report.has_value()) {
    std::fprintf(stderr, "svpp_ams_accellera_test: cosim failed: %s\n",
                 report.error().message.c_str());
    return EXIT_FAILURE;
  }

  const auto vout_sig = report->sc_wavedb.FindSignal("top.vout");
  if (!vout_sig.has_value()) {
    std::fprintf(stderr, "svpp_ams_accellera_test: missing top.vout in sc_wavedb\n");
    return EXIT_FAILURE;
  }

  // At t = 10 ns (10,000 ps = 1 * tau): expected Vout ≈ 1 - e^-1 ≈ 0.6321 V.
  // At t = 25 ns (25,000 ps = 2.5 * tau): expected Vout ≈ 1 - e^-2.5 ≈ 0.9179 V.
  auto read_v = [&](uint64_t t_ps) -> double {
    const auto tv = report->sc_wavedb.ValueAt(*vout_sig, t_ps);
    if (!tv.has_value())
      return -1.0;
    return std::bit_cast<double>(tv->value.Resize(64, false).ToU64().value_or(0));
  };

  const double v_10ns = read_v(10000);
  const double v_25ns = read_v(25000);
  const double exp_10ns = 1.0 - std::exp(-1.0);
  const double exp_25ns = 1.0 - std::exp(-2.5);
  std::printf(
      "svpp_ams_accellera_test: V(10ns)=%.4f (expected %.4f), V(25ns)=%.4f (expected %.4f)\n",
      v_10ns, exp_10ns, v_25ns, exp_25ns);

  if (std::abs(v_10ns - exp_10ns) > 0.05 || std::abs(v_25ns - exp_25ns) > 0.05) {
    std::fprintf(stderr, "svpp_ams_accellera_test: ELN RC step response mismatch!\n");
    return EXIT_FAILURE;
  }

  std::printf("svpp_ams_accellera_test: ALL PASSED\n");
  return EXIT_SUCCESS;
}
