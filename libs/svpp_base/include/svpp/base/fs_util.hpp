/// @file fs_util.hpp
/// @brief Exception-free (`-fno-exceptions`) filesystem helpers for output directory creation
///        and IEEE 1800-2023 §35.5 shared-library candidate probing.

#pragma once

#include <fmt/format.h>

#include <array>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <vector>

#include "svpp/base/error.hpp"

namespace svpp::base {

/// @brief Ensures all parent directories of @p path exist before opening an output file.
/// @param path Target output file path (relative or absolute).
/// @return `OkStatus()` if no parent directory is needed or creation succeeded, or
/// `ErrorCode::kIo`.
[[nodiscard]] inline Status EnsureParentDir(const std::filesystem::path& path) {
  if (!path.has_parent_path()) {
    return OkStatus();
  }
  const std::filesystem::path parent = path.parent_path();
  if (parent.empty()) {
    return OkStatus();
  }
  std::error_code ec;
  (void)std::filesystem::create_directories(parent, ec);
  if (ec) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        fmt::format("failed to create parent directory '{}': {}", parent.string(), ec.message())));
  }
  return OkStatus();
}

/// @brief Builds ordered shared-library probe candidates per IEEE 1800-2023 §35.5 and `-sv_root`.
///
/// Probing order for a path (and subsequently under each relative @p search_roots entry):
/// 1. Exact path (preferring `./<path>` on POSIX when relative, bare, and existing on disk).
/// 2. Platform shared-library extensions when no extension is present (`.dylib`/`.so` on macOS,
///    `.so` on Linux, `.dll` on Windows).
/// 3. `<parent>/lib<stem><ext>` when the filename does not already start with `"lib"`.
///
/// @param base_path Requested shared-library path (with or without extension or `lib` prefix).
/// @param search_roots Ordered `-sv_root` directories searched when @p base_path is relative.
/// @return Deduplicated ordered vector of candidate filesystem paths to probe.
[[nodiscard]] inline std::vector<std::filesystem::path> CollectSharedLibCandidates(
    const std::filesystem::path& base_path,
    std::span<const std::filesystem::path> search_roots = {}) {
  std::vector<std::filesystem::path> out;
  std::unordered_set<std::string> seen;

  auto push_path = [&](const std::filesystem::path& cand) {
    if (cand.empty()) {
      return;
    }
#ifndef _WIN32
    if (cand.is_relative() && !cand.has_parent_path()) {
      std::error_code ec;
      if (std::filesystem::is_regular_file(cand, ec)) {
        const std::filesystem::path dot_rel = std::filesystem::path(".") / cand;
        if (seen.insert(dot_rel.string()).second) {
          out.push_back(dot_rel);
        }
      }
    }
#endif
    if (seen.insert(cand.string()).second) {
      out.push_back(cand);
    }
  };

#ifdef _WIN32
  constexpr std::array<std::string_view, 1> kExts = {".dll"};
#elif defined(__APPLE__)
  constexpr std::array<std::string_view, 2> kExts = {".dylib", ".so"};
#else
  constexpr std::array<std::string_view, 1> kExts = {".so"};
#endif

  auto has_known_shlib_ext = [](const std::filesystem::path& p) -> bool {
    const std::string ext = p.extension().string();
    if (ext.empty()) {
      return false;
    }
#ifdef _WIN32
    auto ascii_ieq = [](std::string_view a, std::string_view b) noexcept -> bool {
      if (a.size() != b.size()) {
        return false;
      }
      for (size_t i = 0; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        const char la =
            (ca >= 'A' && ca <= 'Z') ? static_cast<char>(ca + ('a' - 'A')) : static_cast<char>(ca);
        const char lb =
            (cb >= 'A' && cb <= 'Z') ? static_cast<char>(cb + ('a' - 'A')) : static_cast<char>(cb);
        if (la != lb) {
          return false;
        }
      }
      return true;
    };
    return ascii_ieq(ext, ".dll") || ascii_ieq(ext, ".so") || ascii_ieq(ext, ".dylib");
#else
    return ext == ".so" || ext == ".dylib" || ext == ".dll";
#endif
  };

  auto append_for = [&](const std::filesystem::path& p) {
    push_path(p);
    const std::string fname = p.filename().string();
    const bool has_ext = has_known_shlib_ext(p);
    if (!has_ext) {
      for (std::string_view ext : kExts) {
        push_path(std::filesystem::path(p.string() + std::string(ext)));
      }
    }
    if (!fname.empty() && !fname.starts_with("lib")) {
      const std::filesystem::path parent = p.parent_path();
      if (has_ext) {
        const std::filesystem::path lib_p =
            parent.empty() ? std::filesystem::path("lib" + fname) : (parent / ("lib" + fname));
        push_path(lib_p);
      } else {
        for (std::string_view ext : kExts) {
          const std::string lib_name = "lib" + fname + std::string(ext);
          const std::filesystem::path lib_p =
              parent.empty() ? std::filesystem::path(lib_name) : (parent / lib_name);
          push_path(lib_p);
        }
      }
    }
  };

  append_for(base_path);
  if (base_path.is_relative()) {
    for (const std::filesystem::path& root : search_roots) {
      if (!root.empty()) {
        append_for(root / base_path);
      }
    }
  }
  return out;
}

}  // namespace svpp::base
