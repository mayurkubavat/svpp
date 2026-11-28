#include "svpp/base/error.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>

namespace svpp {

std::string_view ErrorCodeName(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::kIo:
      return "E_IO";
    case ErrorCode::kInvalidOption:
      return "E_INVALID_OPTION";
    case ErrorCode::kCompile:
      return "E_COMPILE";
    case ErrorCode::kElaboration:
      return "E_ELABORATION";
    case ErrorCode::kUnsupportedConstruct:
      return "E_UNSUPPORTED_CONSTRUCT";
    case ErrorCode::kSignalNotFound:
      return "E_SIGNAL_NOT_FOUND";
    case ErrorCode::kScopeNotFound:
      return "E_SCOPE_NOT_FOUND";
    case ErrorCode::kInvalidWidth:
      return "E_INVALID_WIDTH";
    case ErrorCode::kMemoryBudgetExceeded:
      return "E_MEMORY_BUDGET_EXCEEDED";
    case ErrorCode::kRuntime:
      return "E_RUNTIME";
    case ErrorCode::kTimeLimit:
      return "E_TIME_LIMIT";
    case ErrorCode::kWatchdogTimeout:
      return "E_WATCHDOG_TIMEOUT";
    case ErrorCode::kResourceLimit:
      return "E_RESOURCE_LIMIT";
    case ErrorCode::kInternal:
      return "E_INTERNAL";
  }
  return "E_INTERNAL";
}

ExitCode ErrorCodeToExitCode(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::kIo:
    case ErrorCode::kRuntime:
    case ErrorCode::kInternal:
      return ExitCode::kRuntimeIo;
    case ErrorCode::kInvalidOption:
    case ErrorCode::kSignalNotFound:
    case ErrorCode::kScopeNotFound:
    case ErrorCode::kInvalidWidth:
      return ExitCode::kUsage;
    case ErrorCode::kCompile:
    case ErrorCode::kElaboration:
      return ExitCode::kCompile;
    case ErrorCode::kUnsupportedConstruct:
      return ExitCode::kUnsupported;
    case ErrorCode::kMemoryBudgetExceeded:
    case ErrorCode::kTimeLimit:
    case ErrorCode::kWatchdogTimeout:
    case ErrorCode::kResourceLimit:
      return ExitCode::kTimeLimit;
  }
  return ExitCode::kRuntimeIo;
}

std::string Error::Format() const {
  std::string out = fmt::format("[{}] {}", ErrorCodeName(code), message);
  if (loc.IsKnown()) {
    out += fmt::format(" (file#{}:{}:{})", loc.file, loc.line, loc.column);
  }
  if (!suggestions.empty()) {
    out += " (did you mean: ";
    for (size_t i = 0; i < suggestions.size(); ++i) {
      if (i > 0) {
        out += ", ";
      }
      out += suggestions[i];
    }
    out += "?)";
  }
  return out;
}

namespace {

size_t LevenshteinDistance(std::string_view a, std::string_view b) {
  const size_t n = a.size();
  const size_t m = b.size();
  if (n == 0) {
    return m;
  }
  if (m == 0) {
    return n;
  }
  std::vector<size_t> prev(m + 1);
  std::vector<size_t> curr(m + 1);
  for (size_t j = 0; j <= m; ++j) {
    prev[j] = j;
  }
  for (size_t i = 1; i <= n; ++i) {
    curr[0] = i;
    const auto ca = static_cast<unsigned char>(a[i - 1]);
    for (size_t j = 1; j <= m; ++j) {
      const auto cb = static_cast<unsigned char>(b[j - 1]);
      const size_t cost = (std::tolower(ca) == std::tolower(cb)) ? 0u : 1u;
      curr[j] = std::min({prev[j] + 1, curr[j - 1] + 1, prev[j - 1] + cost});
    }
    std::swap(prev, curr);
  }
  return prev[m];
}

}  // namespace

namespace detail {

[[noreturn]] void ReportCheckFailure(const char* file, int line, const char* expr,
                                     const char* msg) noexcept {
  fmt::print(stderr, "SVPP_CHECK failed at {}:{}: {} ({})\n", file, line, expr, msg);
  std::abort();
}

}  // namespace detail

std::vector<std::string> DidYouMean(std::string_view needle,
                                    std::span<const std::string_view> candidates,
                                    size_t max_results) {
  if (needle.empty() || max_results == 0 || candidates.empty()) {
    return {};
  }
  struct Scored {
    size_t dist;
    std::string_view text;
  };
  const size_t max_dist = std::max<size_t>(2, needle.size() / 2);
  std::vector<Scored> scored;
  scored.reserve(candidates.size());
  for (std::string_view cand : candidates) {
    if (cand.empty()) {
      continue;
    }
    const size_t dist = LevenshteinDistance(needle, cand);
    if (dist <= max_dist) {
      scored.push_back(Scored{.dist = dist, .text = cand});
    }
  }
  std::ranges::sort(scored, [](const Scored& lhs, const Scored& rhs) {
    if (lhs.dist != rhs.dist) {
      return lhs.dist < rhs.dist;
    }
    return lhs.text < rhs.text;
  });

  std::vector<std::string> out;
  const size_t take = std::min(max_results, scored.size());
  out.reserve(take);
  for (size_t i = 0; i < take; ++i) {
    out.emplace_back(scored[i].text);
  }
  return out;
}

}  // namespace svpp
