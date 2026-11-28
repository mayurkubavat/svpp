#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace {

struct TempWorkDir {
  std::filesystem::path dir;

  TempWorkDir() {
    std::error_code ec;
    const std::filesystem::path base = std::filesystem::temp_directory_path(ec);
    const std::string name = "svpp_fuzz_sim_" + std::to_string(static_cast<long>(::getpid()));
    dir = (ec ? std::filesystem::path("/tmp") : base) / name;
    std::filesystem::create_directories(dir, ec);
  }

  ~TempWorkDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

const std::filesystem::path& SharedWorkDir() {
  static const TempWorkDir kWorkDir;
  return kWorkDir.dir;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size > 8192u) {
    return 0;
  }

  std::string input(reinterpret_cast<const char*>(data), size);
  svpp::frontend::CompileOptions copts;
  svpp::frontend::CompileResult compiled =
      svpp::frontend::CompileStringWithDiagnostics("fuzz_sim.sv", std::move(input), copts);
  if (!compiled.Ok()) {
    return 0;
  }

  svpp::sim::RunOptions ropts;
  ropts.backend = svpp::sim::BackendKind::kCpuScalar;
  ropts.max_time = 200;
  ropts.strict_time_limit = true;
  ropts.max_deltas_per_time = 200;
  ropts.max_loop_iters = 1000;
  ropts.max_recursion_depth = 32;
  ropts.max_mem_mb = 16;
  ropts.work_dir = SharedWorkDir();

  svpp::wavedb::WaveDb db;
  db.SetMemoryCapMb(4);
  svpp::wavedb::WaveDbRecorder recorder(db, *compiled.design);

  svpp::sim::Kernel kernel(*compiled.design, ropts);
  recorder.CaptureInitial(kernel.State());
  kernel.SetPhaseHook(&recorder);

  auto run = kernel.Run();
  if (run.has_value() && !db.Signals().empty()) {
    (void)db.InspectState(run->end_time, "*", 8).ToJson(1024);
  }

  return 0;
}
