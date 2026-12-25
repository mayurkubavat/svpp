/// @file cli_log_stream.cpp
/// @brief Implementation of `StreamingUvmReportTracker` and `StreamingLogWriter` (`apps/svpp`).

#include "cli_log_stream.hpp"

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include <limits>

#include "cli_log.hpp"

namespace svpp::cli {

namespace {

constexpr std::string_view kUvmSummaryHeader = "--- UVM Report Summary ---";
constexpr std::string_view kUvmReportCountsById = "** Report counts by id";

[[nodiscard]] std::string_view TrimLeft(std::string_view s) noexcept {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
    s.remove_prefix(1u);
  }
  return s;
}

[[nodiscard]] std::string_view TrimRight(std::string_view s) noexcept {
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
    s.remove_suffix(1u);
  }
  return s;
}

[[nodiscard]] bool ParseSeverityCountLine(std::string_view line, bool& is_count_line,
                                          uint64_t& count_out) noexcept {
  is_count_line = false;
  count_out = 0u;
  const std::string_view trimmed = TrimRight(TrimLeft(line));
  std::string_view rest;
  if (trimmed.starts_with("UVM_ERROR")) {
    rest = trimmed.substr(9u);
  } else if (trimmed.starts_with("UVM_FATAL")) {
    rest = trimmed.substr(9u);
  } else {
    return false;
  }
  if (rest.empty() || (rest.front() != ' ' && rest.front() != '\t' && rest.front() != ':')) {
    return false;
  }
  const std::string_view after_ws = TrimLeft(rest);
  if (!after_ws.starts_with(':')) {
    return false;
  }
  const std::string_view digits = TrimLeft(after_ws.substr(1u));
  if (digits.empty()) {
    return false;
  }
  uint64_t val = 0u;
  size_t idx = 0u;
  while (idx < digits.size() && digits[idx] >= '0' && digits[idx] <= '9') {
    const uint64_t d = static_cast<uint64_t>(digits[idx] - '0');
    val = (val > (std::numeric_limits<uint64_t>::max() - d) / 10u)
              ? std::numeric_limits<uint64_t>::max()
              : (val * 10u + d);
    ++idx;
  }
  if (idx == 0u || idx != digits.size()) {
    return false;
  }
  is_count_line = true;
  count_out = val;
  return val > 0u;
}

[[nodiscard]] bool IsStandaloneErrorLine(std::string_view trimmed) noexcept {
  if (!trimmed.starts_with("UVM_ERROR ") && !trimmed.starts_with("UVM_FATAL ")) {
    return false;
  }
  bool is_count = false;
  uint64_t count = 0u;
  if (ParseSeverityCountLine(trimmed, is_count, count)) {
    return true;
  }
  return !is_count;
}

}  // namespace

void StreamingUvmReportTracker::ProcessCompleteLine(std::string_view line,
                                                    bool has_newline) noexcept {
  if (line.find(kUvmSummaryHeader) != std::string_view::npos) {
    saw_summary_ = true;
    summary_has_errors_ = false;
    in_summary_ = has_newline;
    return;
  }
  const std::string_view trimmed = TrimRight(TrimLeft(line));
  if (in_summary_) {
    if (trimmed.starts_with(kUvmReportCountsById)) {
      in_summary_ = false;
    } else {
      bool is_count = false;
      uint64_t count = 0u;
      if (ParseSeverityCountLine(trimmed, is_count, count)) {
        summary_has_errors_ = true;
      }
    }
  }
  if (!saw_summary_ && !standalone_has_errors_) {
    if (IsStandaloneErrorLine(trimmed)) {
      standalone_has_errors_ = true;
    }
  }
}

void StreamingUvmReportTracker::HandlePendingOverflow() noexcept {
  if (!line_overflowed_) {
    if (pending_line_.find(kUvmSummaryHeader) != std::string_view::npos) {
      overflow_saw_summary_hdr_ = true;
      saw_summary_ = true;
      summary_has_errors_ = false;
      in_summary_ = false;
    } else {
      const std::string_view trimmed = TrimLeft(pending_line_);
      if (in_summary_ && trimmed.starts_with(kUvmReportCountsById)) {
        in_summary_ = false;
      }
      if (!saw_summary_ && !standalone_has_errors_ &&
          (trimmed.starts_with("UVM_ERROR ") || trimmed.starts_with("UVM_FATAL "))) {
        standalone_has_errors_ = true;
      }
    }
    line_overflowed_ = true;
  } else if (pending_line_.find(kUvmSummaryHeader) != std::string_view::npos) {
    overflow_saw_summary_hdr_ = true;
    saw_summary_ = true;
    summary_has_errors_ = false;
    in_summary_ = false;
  }
  if (pending_line_.size() > kSummaryTailKeep) {
    pending_line_.erase(0u, pending_line_.size() - kSummaryTailKeep);
  }
}

void StreamingUvmReportTracker::Feed(std::string_view chunk) {
  size_t pos = 0u;
  while (pos < chunk.size()) {
    const size_t nl = chunk.find('\n', pos);
    if (nl == std::string_view::npos) {
      pending_line_.append(chunk.substr(pos));
      if (pending_line_.size() > kMaxLineBuf || line_overflowed_) {
        HandlePendingOverflow();
      }
      break;
    }
    const std::string_view seg = chunk.substr(pos, nl - pos);
    if (!line_overflowed_ && pending_line_.empty()) {
      ProcessCompleteLine(seg, /*has_newline=*/true);
    } else if (!line_overflowed_) {
      pending_line_.append(seg);
      ProcessCompleteLine(pending_line_, /*has_newline=*/true);
      pending_line_.clear();
    } else {
      pending_line_.append(seg);
      if (pending_line_.find(kUvmSummaryHeader) != std::string_view::npos) {
        overflow_saw_summary_hdr_ = true;
        saw_summary_ = true;
        summary_has_errors_ = false;
      }
      if (overflow_saw_summary_hdr_) {
        in_summary_ = true;
      }
      line_overflowed_ = false;
      overflow_saw_summary_hdr_ = false;
      pending_line_.clear();
    }
    pos = nl + 1u;
  }
}

void StreamingUvmReportTracker::Finish() {
  if (pending_line_.empty() && !line_overflowed_) {
    return;
  }
  if (!line_overflowed_) {
    ProcessCompleteLine(pending_line_, /*has_newline=*/false);
  } else if (pending_line_.find(kUvmSummaryHeader) != std::string_view::npos) {
    saw_summary_ = true;
    summary_has_errors_ = false;
    in_summary_ = false;
  }
  pending_line_.clear();
  line_overflowed_ = false;
  overflow_saw_summary_hdr_ = false;
}

bool StreamingUvmReportTracker::HasErrors() const noexcept {
  if (pending_line_.empty() && !line_overflowed_) {
    return saw_summary_ ? summary_has_errors_ : standalone_has_errors_;
  }
  if (pending_line_.find(kUvmSummaryHeader) != std::string_view::npos) {
    return false;
  }
  if (line_overflowed_) {
    return saw_summary_ ? summary_has_errors_ : standalone_has_errors_;
  }
  const std::string_view trimmed = TrimRight(TrimLeft(pending_line_));
  if (saw_summary_) {
    if (summary_has_errors_) {
      return true;
    }
    if (in_summary_ && !trimmed.starts_with(kUvmReportCountsById)) {
      bool is_count = false;
      uint64_t count = 0u;
      if (ParseSeverityCountLine(trimmed, is_count, count)) {
        return true;
      }
    }
    return false;
  }
  if (standalone_has_errors_) {
    return true;
  }
  return IsStandaloneErrorLine(trimmed);
}

void StreamingUvmReportTracker::Reset() noexcept {
  pending_line_.clear();
  line_overflowed_ = false;
  overflow_saw_summary_hdr_ = false;
  saw_summary_ = false;
  in_summary_ = false;
  summary_has_errors_ = false;
  standalone_has_errors_ = false;
}

bool StreamingLogWriter::DetectInteractive(std::FILE* stream) noexcept {
  if (stream == nullptr) {
    return false;
  }
#ifdef _WIN32
  const int fd = ::_fileno(stream);
  return fd >= 0 && ::_isatty(fd) != 0;
#else
  const int fd = ::fileno(stream);
  return fd >= 0 && ::isatty(fd) != 0;
#endif
}

StreamingLogWriter::StreamingLogWriter(bool to_stdout, bool tee_to_log, std::FILE* out_stream,
                                       std::optional<bool> interactive_override)
    : last_flush_(std::chrono::steady_clock::now()),
      out_stream_(out_stream),
      to_stdout_(to_stdout),
      tee_to_log_(tee_to_log),
      interactive_(interactive_override.value_or(DetectInteractive(out_stream))) {
  buf_.reserve(kPipeLineFlushBytes);
}

StreamingLogWriter::~StreamingLogWriter() noexcept {
  Flush();
}

void StreamingLogWriter::Attach(svpp::sim::RunOptions& run_opts, bool enable_stream,
                                bool needs_capture) {
  attached_stream_ = enable_stream;
  if (!enable_stream) {
    run_opts.capture_stdout = true;
    run_opts.stdout_sink = nullptr;
    run_opts.stdout_flush_sink = nullptr;
    return;
  }
  run_opts.capture_stdout = needs_capture;
  run_opts.stdout_sink = [this](std::string_view chunk) { Write(chunk); };
  run_opts.stdout_flush_sink = [this]() { Flush(); };
}

void StreamingLogWriter::Write(std::string_view chunk) {
  if (chunk.empty()) {
    return;
  }
  uvm_tracker_.Feed(chunk);
  buf_.append(chunk);
  if (buf_.size() >= kBlockFlushBytes) {
    Flush();
    return;
  }
  const bool has_nl = (chunk.find('\n') != std::string_view::npos);
  if (!has_nl) {
    return;
  }
  if (interactive_) {
    Flush();
    return;
  }
  if (buf_.size() >= kPipeLineFlushBytes) {
    Flush();
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  if (now - last_flush_ >= kPipeFlushInterval) {
    Flush();
  }
}

void StreamingLogWriter::Flush() noexcept {
  if (!buf_.empty()) {
    if (to_stdout_ && out_stream_ != nullptr) {
      (void)std::fwrite(buf_.data(), 1u, buf_.size(), out_stream_);
      (void)std::fflush(out_stream_);
    }
    if (tee_to_log_) {
      CliLogAppend(buf_);
      CliLogFlush();
    }
    buf_.clear();
    ++flush_count_;
    last_flush_ = std::chrono::steady_clock::now();
    return;
  }
  if (attached_stream_ || flush_count_ > 0u) {
    if (to_stdout_ && out_stream_ != nullptr) {
      (void)std::fflush(out_stream_);
    }
    if (tee_to_log_) {
      CliLogFlush();
    }
    last_flush_ = std::chrono::steady_clock::now();
  }
}

void StreamingLogWriter::Finish() noexcept {
  Flush();
  uvm_tracker_.Finish();
}

void StreamingLogWriter::PrintFallbackStdout(std::string_view text) const {
  if (!attached_stream_) {
    CliPrintStdout(text);
  }
}

}  // namespace svpp::cli
