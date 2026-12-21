// =============================================================================
// kernel_file_io_state.hpp — Internal IEEE 1800-2023 §21 File I/O & Time State
// =============================================================================

/// @file kernel_file_io_state.hpp
/// @brief Internal state for IEEE 1800-2023 §21 file descriptors (MCD + bit-31
///        FDs), `$timeformat` settings, active working directory, and the local
///        string interning pool composed into `Kernel::Impl`.

#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

namespace svpp::sim::detail {

/// File I/O, `$timeformat`, and local string pool state composed into `Kernel::Impl`.
struct FileIoRuntimeState {
  struct TimeFormatState {
    bool configured = false;
    int32_t units_exp = -9;
    uint32_t prec_digits = 0;
    std::string suffix;
    uint32_t min_width = 20;
  };

  struct OpenFile {
    std::fstream stream;
    std::string mode;
    bool readable = false;
    bool writable = false;
    int32_t last_error = 0;
    std::string last_error_msg;
    std::optional<unsigned char> pushed;
  };

  TimeFormatState time_format;
  std::unordered_map<uint64_t, std::string> local_string_pool;
  uint64_t next_local_str_id = 1;
  std::array<std::unique_ptr<OpenFile>, 31> mcd_channels;  ///< MCD bits 1..30 (bit 0 = stdout).
  std::unordered_map<uint32_t, std::unique_ptr<OpenFile>> open_files;  ///< Bit-31 FDs.
  uint32_t next_fd_id = 3;  ///< 0=stdin, 1=stdout, 2=stderr reserved per IEEE §21.3.1.
  std::filesystem::path active_work_dir;
};

}  // namespace svpp::sim::detail
