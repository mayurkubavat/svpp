/// @file cli_log_stream.hpp
/// @brief Buffered live runtime stdout streaming (`StreamingLogWriter`) and O(1)-memory
///        incremental UVM report error tracking (`StreamingUvmReportTracker`) (`apps/svpp`).

#pragma once

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

#include "svpp/sim/kernel.hpp"

namespace svpp::cli {

/// Incrementally tracks UVM report errors across arbitrary streamed output chunks with O(1)
/// memory, matching `HasUvmReportErrors` semantics identically.
class StreamingUvmReportTracker {
 public:
  /// Feeds the next simulation stdout chunk (may split lines arbitrarily across calls).
  void Feed(std::string_view chunk);

  /// Finalizes any trailing partial line without a newline at end-of-run.
  void Finish();

  /// Returns true iff an authoritative UVM Report Summary reported nonzero `UVM_ERROR`/`UVM_FATAL`
  /// counts, or (if no summary appeared) standalone runtime `UVM_ERROR`/`UVM_FATAL` lines appeared.
  [[nodiscard]] bool HasErrors() const noexcept;

  /// Resets all accumulated tracking state.
  void Reset() noexcept;

 private:
  static constexpr size_t kMaxLineBuf = 65536u;
  static constexpr size_t kSummaryTailKeep = 32u;

  void ProcessCompleteLine(std::string_view line, bool has_newline) noexcept;
  void HandlePendingOverflow() noexcept;

  std::string pending_line_;
  bool line_overflowed_ = false;
  bool overflow_saw_summary_hdr_ = false;
  bool saw_summary_ = false;
  bool in_summary_ = false;
  bool summary_has_errors_ = false;
  bool standalone_has_errors_ = false;
};

/// Buffered simulation stdout writer that streams runtime logs live to `stdout` (and the active
/// `CliLogTee` logfile when configured), flushing on every newline in both interactive and piped
/// modes (with a 64 KiB safety cap for newline-less lines), while tracking UVM report errors.
class StreamingLogWriter {
 public:
  /// Block flush threshold in bytes (64 KiB).
  static constexpr size_t kBlockFlushBytes = 65536u;
  /// Newline-aligned flush threshold in bytes when piped (4 KiB).
  static constexpr size_t kPipeLineFlushBytes = 4096u;
  /// Maximum flush interval when piped and receiving newline-terminated lines (250 ms).
  static constexpr std::chrono::milliseconds kPipeFlushInterval{250};

  /// Constructs a streaming log writer targeting @p out_stream and optionally the active logfile.
  explicit StreamingLogWriter(bool to_stdout = true, bool tee_to_log = true,
                              std::FILE* out_stream = stdout,
                              std::optional<bool> interactive_override = std::nullopt);

  ~StreamingLogWriter() noexcept;

  StreamingLogWriter(const StreamingLogWriter&) = delete;
  StreamingLogWriter& operator=(const StreamingLogWriter&) = delete;
  StreamingLogWriter(StreamingLogWriter&&) = delete;
  StreamingLogWriter& operator=(StreamingLogWriter&&) = delete;

  /// Configures @p run_opts for live streaming when @p enable_stream is true, disabling
  /// `capture_stdout` unless @p needs_capture is also true.
  void Attach(svpp::sim::RunOptions& run_opts, bool enable_stream, bool needs_capture);

  /// Buffers and conditionally flushes a live simulation stdout chunk.
  void Write(std::string_view chunk);

  /// Flushes buffered bytes immediately to `stdout` and the active logfile tee.
  void Flush() noexcept;

  /// Flushes remaining buffered bytes and finalizes incremental UVM report tracking.
  void Finish() noexcept;

  /// Prints @p text via `CliPrintStdout` only if streaming was not attached (prevents duplicates).
  void PrintFallbackStdout(std::string_view text) const;

  /// Returns true if `Attach` enabled live streaming on this writer.
  [[nodiscard]] bool IsAttached() const noexcept { return attached_stream_; }

  /// Returns true iff interactive TTY line-buffering mode is active.
  [[nodiscard]] bool IsInteractive() const noexcept { return interactive_; }

  /// Returns true iff incremental UVM report tracking detected any `UVM_ERROR` or `UVM_FATAL`.
  [[nodiscard]] bool HasUvmErrors() const noexcept { return uvm_tracker_.HasErrors(); }

  /// Returns the UVM error flag override for `ClassifyRun` when streaming was attached.
  [[nodiscard]] std::optional<bool> UvmErrorOverride() const noexcept {
    return attached_stream_ ? std::optional<bool>(uvm_tracker_.HasErrors()) : std::nullopt;
  }

  /// Returns the total number of flush operations performed (diagnostic/testing helper).
  [[nodiscard]] uint64_t FlushCount() const noexcept { return flush_count_; }

 private:
  static bool DetectInteractive(std::FILE* stream) noexcept;

  std::string buf_;
  StreamingUvmReportTracker uvm_tracker_;
  std::chrono::steady_clock::time_point last_flush_;
  std::FILE* out_stream_ = stdout;
  uint64_t flush_count_ = 0u;
  bool to_stdout_ = true;
  bool tee_to_log_ = true;
  bool interactive_ = false;
  bool attached_stream_ = false;
};

}  // namespace svpp::cli
