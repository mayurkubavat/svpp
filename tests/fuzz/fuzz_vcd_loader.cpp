#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>

#include "svpp/wavedb/wavedb.hpp"

namespace {

struct TempVcdFile {
  std::filesystem::path path;

  TempVcdFile() {
    std::error_code ec;
    const std::filesystem::path base = std::filesystem::temp_directory_path(ec);
    const std::string name =
        "svpp_fuzz_vcd_" + std::to_string(static_cast<long>(::getpid())) + ".vcd";
    path = (ec ? std::filesystem::path("/tmp") : base) / name;
  }

  ~TempVcdFile() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
};

const std::filesystem::path& SharedTempVcdPath() {
  static const TempVcdFile kTemp;
  return kTemp.path;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size > 65536u) {
    return 0;
  }

  const std::filesystem::path& vcd_path = SharedTempVcdPath();
  {
    std::ofstream out(vcd_path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
      return 0;
    }
    if (size > 0u) {
      out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    }
  }

  constexpr uint64_t kMaxWaveBytes = 4ULL * 1024ULL * 1024ULL;
  auto loaded = svpp::wavedb::WaveDb::LoadVcd(vcd_path, kMaxWaveBytes);
  if (!loaded.has_value()) {
    return 0;
  }

  const svpp::wavedb::WaveDb& db = *loaded;
  (void)db.Stats().ToJson();
  (void)db.InspectState(db.MaxTime(), "*", 16).ToJson(2048);
  (void)db.QueryWaveWindow("*", 0, db.MaxTime(), 16).ToJson(2048);
  if (!db.Signals().empty()) {
    const std::string& first_path = db.Signals().front().path;
    (void)db.ValueAtPath(first_path, db.MaxTime());
    (void)db.FindXOrigin(first_path, db.MaxTime(), 4).ToJson(2048);
  }

  return 0;
}
