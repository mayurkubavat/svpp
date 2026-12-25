/// @file cli_log.hpp
/// @brief Cross-platform simulation logfile teeing (`-l` / `-log` / `-logfile` / `--log`)
///        and stdout/stderr output helpers (`apps/svpp`).

#pragma once

#include <filesystem>
#include <fstream>
#include <ostream>
#include <streambuf>
#include <string_view>

#include "svpp/base/error.hpp"

namespace svpp::cli {

/// RAII logfile sink that tees CLI stdout, stderr, diagnostics, and Tcl stream output
/// to an optional user-specified logfile without corrupting structured JSON stdout.
class CliLogTee {
 public:
  CliLogTee() = default;
  ~CliLogTee();

  CliLogTee(const CliLogTee&) = delete;
  CliLogTee& operator=(const CliLogTee&) = delete;

  /// Opens `path` for truncated binary writing (creating parent directories) and registers
  /// this tee as the active CLI logfile sink until `Close()` or destruction.
  [[nodiscard]] svpp::Status Open(const std::filesystem::path& path);

  /// Appends raw bytes to the logfile if open.
  void Append(std::string_view text) noexcept;

  /// Flushes buffered bytes to the logfile if open.
  void Flush() noexcept;

  /// Flushes and closes the logfile, returning any write error.
  [[nodiscard]] svpp::Status Close();

  /// Returns true when a logfile is currently open.
  [[nodiscard]] bool IsOpen() const noexcept { return file_.is_open(); }

  /// Returns the currently active process-wide CLI log sink, or `nullptr`.
  [[nodiscard]] static CliLogTee* Active() noexcept;

 private:
  std::filesystem::path path_;
  std::ofstream file_;
  CliLogTee* prev_active_ = nullptr;
  bool active_installed_ = false;
  bool write_failed_ = false;
};

/// `std::streambuf` adapter forwarding writes to an underlying `std::ostream` AND the active
/// `CliLogTee` (if any).
class CliTeeStreamBuf final : public std::streambuf {
 public:
  explicit CliTeeStreamBuf(std::ostream* primary, bool tee_to_log = true) noexcept
      : primary_(primary), tee_to_log_(tee_to_log) {}

 protected:
  int_type overflow(int_type ch) override;
  std::streamsize xsputn(const char* s, std::streamsize count) override;
  int sync() override;

 private:
  std::ostream* primary_ = nullptr;
  bool tee_to_log_ = true;
};

/// Lightweight `std::ostream` wrapper pairing a `CliTeeStreamBuf` with a primary stream.
class CliTeeOStream final : public std::ostream {
 public:
  explicit CliTeeOStream(std::ostream* primary, bool tee_to_log = true)
      : std::ostream(nullptr), buf_(primary, tee_to_log) {
    rdbuf(&buf_);
  }

  ~CliTeeOStream() override { rdbuf(nullptr); }

  CliTeeOStream(const CliTeeOStream&) = delete;
  CliTeeOStream& operator=(const CliTeeOStream&) = delete;

 private:
  CliTeeStreamBuf buf_;
};

/// Writes `text` to `stdout` and tees it to the active `CliLogTee` (unless `tee_to_log` is false).
void CliPrintStdout(std::string_view text, bool tee_to_log = true);

/// Writes `text` to `stderr` and tees it to the active `CliLogTee`.
void CliPrintStderr(std::string_view text);

/// Appends `text` only to the active `CliLogTee` (no console output).
void CliLogAppend(std::string_view text) noexcept;

/// Flushes the active `CliLogTee` (if any) to disk.
void CliLogFlush() noexcept;

}  // namespace svpp::cli
