/// @file cli_log.cpp
/// @brief Implementation of cross-platform simulation logfile teeing (`apps/svpp`).

#include "cli_log.hpp"

#include <fmt/format.h>

#include <cstdio>

#include "svpp/base/fs_util.hpp"

namespace svpp::cli {

namespace {

CliLogTee* g_active_log = nullptr;

}  // namespace

CliLogTee::~CliLogTee() {
  const auto ignored = Close();
  (void)ignored;
}

svpp::Status CliLogTee::Open(const std::filesystem::path& path) {
  SVPP_RETURN_IF_ERROR(Close());
  SVPP_RETURN_IF_ERROR(svpp::base::EnsureParentDir(path));
  file_.open(path, std::ios::binary | std::ios::trunc);
  if (!file_.is_open()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kIo, fmt::format("cannot open log file '{}'", path.string())));
  }
  path_ = path;
  write_failed_ = false;
  prev_active_ = g_active_log;
  g_active_log = this;
  active_installed_ = true;
  return svpp::OkStatus();
}

void CliLogTee::Append(std::string_view text) noexcept {
  if (!file_.is_open() || text.empty()) {
    return;
  }
  file_.write(text.data(), static_cast<std::streamsize>(text.size()));
  if (text.find('\n') != std::string_view::npos) {
    file_.flush();
  }
  if (!file_.good()) {
    write_failed_ = true;
  }
}

void CliLogTee::Flush() noexcept {
  if (!file_.is_open()) {
    return;
  }
  file_.flush();
  if (!file_.good()) {
    write_failed_ = true;
  }
}

svpp::Status CliLogTee::Close() {
  if (active_installed_) {
    if (g_active_log == this) {
      g_active_log = prev_active_;
    }
    prev_active_ = nullptr;
    active_installed_ = false;
  }
  if (!file_.is_open()) {
    return svpp::OkStatus();
  }
  file_.flush();
  const bool ok = file_.good() && !write_failed_;
  file_.close();
  if (!ok) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kIo, fmt::format("failed writing log file '{}'", path_.string())));
  }
  return svpp::OkStatus();
}

CliLogTee* CliLogTee::Active() noexcept {
  return g_active_log;
}

CliTeeStreamBuf::int_type CliTeeStreamBuf::overflow(int_type ch) {
  if (traits_type::eq_int_type(ch, traits_type::eof())) {
    return traits_type::not_eof(ch);
  }
  const char c = traits_type::to_char_type(ch);
  if (primary_ != nullptr) {
    primary_->put(c);
  }
  if (tee_to_log_) {
    CliLogAppend(std::string_view(&c, 1u));
  }
  return ch;
}

std::streamsize CliTeeStreamBuf::xsputn(const char* s, std::streamsize count) {
  if (count <= 0 || s == nullptr) {
    return 0;
  }
  if (primary_ != nullptr) {
    primary_->write(s, count);
  }
  if (tee_to_log_) {
    CliLogAppend(std::string_view(s, static_cast<size_t>(count)));
  }
  return count;
}

int CliTeeStreamBuf::sync() {
  if (primary_ != nullptr) {
    primary_->flush();
  }
  if (tee_to_log_) {
    CliLogFlush();
  }
  return 0;
}

void CliPrintStdout(std::string_view text, bool tee_to_log) {
  if (!text.empty()) {
    (void)std::fwrite(text.data(), 1u, text.size(), stdout);
    if (text.find('\n') != std::string_view::npos) {
      (void)std::fflush(stdout);
    }
    if (tee_to_log) {
      CliLogAppend(text);
    }
  }
}

void CliPrintStderr(std::string_view text) {
  if (!text.empty()) {
    (void)std::fwrite(text.data(), 1u, text.size(), stderr);
    if (text.find('\n') != std::string_view::npos) {
      (void)std::fflush(stderr);
    }
    CliLogAppend(text);
  }
}

void CliLogAppend(std::string_view text) noexcept {
  if (CliLogTee* log = CliLogTee::Active(); log != nullptr) {
    log->Append(text);
  }
}

void CliLogFlush() noexcept {
  if (CliLogTee* log = CliLogTee::Active(); log != nullptr) {
    log->Flush();
  }
}

}  // namespace svpp::cli
