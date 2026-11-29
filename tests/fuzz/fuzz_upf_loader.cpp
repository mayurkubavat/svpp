#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/lp/lp_engine.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

constexpr std::string_view kBaseDesignSv = R"sv(
module core_unit(
  input  logic       clk,
  input  logic       rst_n,
  input  logic [7:0] din,
  output logic [7:0] reg_normal,
  output logic [7:0] reg_retained
);
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      reg_normal   <= 8'h00;
      reg_retained <= 8'h00;
    end else begin
      reg_normal   <= din;
      reg_retained <= din ^ 8'h5A;
    end
  end
endmodule

module top;
  logic       clk = 0;
  logic       rst_n = 0;
  logic       pwr_en = 1;
  logic       pwr_ack = 0;
  logic       iso_en = 0;
  logic       ret_save = 0;
  logic       ret_restore = 0;
  logic [7:0] din = 8'hA5;
  logic [7:0] reg_normal;
  logic [7:0] reg_retained;

  core_unit u_core(
    .clk(clk),
    .rst_n(rst_n),
    .din(din),
    .reg_normal(reg_normal),
    .reg_retained(reg_retained)
  );

  always #5 clk = ~clk;

  initial begin
    #2 rst_n = 1;
    #5 iso_en = 1;
    #2 ret_save = 1;
    #2 ret_save = 0;
    #2 pwr_en = 0;
    #5 pwr_en = 1;
    #2 ret_restore = 1;
    #2 ret_restore = 0;
    #2 iso_en = 0;
    #2 $finish;
  end
endmodule
)sv";

// Sandbox Tcl prologue neutralizing OS, I/O, process-exit, and unbounded-loop builtins
// while keeping all IEEE 1801 UPF Tcl commands active for fuzzing.
constexpr std::string_view kTclSandboxPrologue =
    "foreach _svpp_cmd {exec exit open file source socket load after vwait puts gets read glob "
    "cd pwd interp while for foreach proc eval uplevel subst package fconfigure flush chan close "
    "rename} { catch { rename $_svpp_cmd {} } }\n";

const svpp::ir::SimDesign& SharedDesign() {
  static const svpp::ir::SimDesign kDesign = []() {
    auto res = svpp::frontend::CompileString("fuzz_lp_top.sv", std::string(kBaseDesignSv));
    return res.has_value() ? std::move(*res) : svpp::ir::SimDesign{};
  }();
  return kDesign;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size > 8192u) {
    return 0;
  }

  const std::string_view raw(reinterpret_cast<const char*>(data), size);
  (void)svpp::lp::ParseLpCorruptPolicy(raw);
  (void)svpp::lp::ParseLpLintMode(raw);

  // Reject NUL bytes that truncate C-string Tcl_Eval prematurely.
  if (raw.find('\0') != std::string_view::npos) {
    return 0;
  }

  std::string script;
  script.reserve(kTclSandboxPrologue.size() + raw.size());
  script.append(kTclSandboxPrologue);
  script.append(raw);

  svpp::sim::LpOptions opts;
  opts.upf_inline = std::move(script);
  opts.lint_mode = svpp::sim::LpLintMode::kWarn;
  opts.corrupt_policy = svpp::sim::LpCorruptPolicy::kX;
  opts.seed = 1;
  opts.use_global_simcontext = false;

  auto engine = svpp::lp::CreateLpEngine(opts);
  if (engine == nullptr) {
    return 0;
  }

  svpp::sim::RunOptions ropts;
  ropts.backend = svpp::sim::BackendKind::kCpuScalar;
  ropts.max_time = 40;
  ropts.strict_time_limit = true;
  ropts.max_deltas_per_time = 100;
  ropts.max_loop_iters = 500;
  ropts.max_recursion_depth = 16;

  svpp::sim::Kernel kernel(SharedDesign(), ropts);
  kernel.SetPowerIntentEngine(engine.get());
  (void)kernel.Run();

  const auto summary = engine->Summary();
  (void)svpp::lp::FormatPowerSummaryJson(summary);
  (void)svpp::lp::FormatPowerSummaryText(summary);

  return 0;
}

// `libsystemc` provides `main()` which invokes `sc_main(argc, argv)`, shadowing
// libFuzzer's own `main()` on macOS. Delegate `sc_main` into `LLVMFuzzerRunDriver`
// so the fuzzer driver executes when SystemC owns process entry.
extern "C" int LLVMFuzzerRunDriver(int* argc, char*** argv, int (*UserCb)(const uint8_t*, size_t));

extern "C" int sc_main(int argc, char** argv) {
  return LLVMFuzzerRunDriver(&argc, &argv, LLVMFuzzerTestOneInput);
}
