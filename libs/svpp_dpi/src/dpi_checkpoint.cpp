// =============================================================================
// libs/svpp_dpi/src/dpi_checkpoint.cpp — DPI-C Checkpoint Metadata Codec
// =============================================================================
//
// @file dpi_checkpoint.cpp
// @brief Implements secure `DpiRuntime::SerializeMetadata` and
//        `DpiRuntime::RestoreMetadata` without arbitrary untrusted `dlopen`.
//
// Security invariants:
//   - Checkpoints NEVER trigger `dlopen` on arbitrary filesystem paths by
//     default; restored library paths must already be pre-loaded via `-sv_lib`
//     (matched by path or basename) or explicitly allowed via a canonicalized
//     `AddTrustedCheckpointLibDir()` directory.
//   - Embedded NUL bytes and `..` traversal components are unconditionally
//     rejected before any filesystem query.
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/dpi/dpi.hpp"

namespace svpp::dpi {

namespace {

constexpr uint32_t kDpiCkptMagic = 0x44504931u;  // "DPI1"

bool HasUnsafePathSyntax(std::string_view raw) noexcept {
  if (raw.empty() || raw.find('\0') != std::string_view::npos) {
    return true;
  }
  const std::filesystem::path p(raw);
  for (const auto& part : p) {
    if (part == "..") {
      return true;
    }
  }
  return false;
}

bool IsPathWithinTrustedDir(const std::filesystem::path& candidate_canon,
                            const std::filesystem::path& trusted_dir) {
  std::error_code ec;
  const std::filesystem::path dir_canon = std::filesystem::canonical(trusted_dir, ec);
  if (ec || !std::filesystem::is_directory(dir_canon, ec)) {
    return false;
  }
  auto dit = dir_canon.begin();
  auto cit = candidate_canon.begin();
  for (; dit != dir_canon.end(); ++dit, ++cit) {
    if (cit == candidate_canon.end() || *cit != *dit) {
      return false;
    }
  }
  // Must be strictly inside the trusted directory (not the directory itself).
  return cit != candidate_canon.end();
}

bool MatchesPreloadedLibrary(std::string_view ckpt_path, const std::vector<std::string>& loaded) {
  if (std::ranges::find(loaded, ckpt_path) != loaded.end()) {
    return true;
  }
  const std::filesystem::path req(ckpt_path);
  const std::filesystem::path req_name = req.filename();
  if (req_name.empty()) {
    return false;
  }
  std::error_code ec;
  const std::filesystem::path req_canon = std::filesystem::weakly_canonical(req, ec);
  for (const std::string& lp : loaded) {
    const std::filesystem::path lp_path(lp);
    std::error_code lec;
    if (!ec && std::filesystem::weakly_canonical(lp_path, lec) == req_canon && !lec) {
      return true;
    }
    if (!lp_path.filename().empty() && lp_path.filename() == req_name) {
      return true;
    }
  }
  return false;
}

}  // namespace

void DpiRuntime::AddTrustedCheckpointLibDir(std::filesystem::path dir) {
  if (!dir.empty()) {
    trusted_ckpt_lib_dirs_.push_back(std::move(dir));
  }
}

Result<std::vector<uint8_t>> DpiRuntime::SerializeMetadata() const {
  std::vector<uint8_t> out;
  auto push_u32 = [&](uint32_t v) {
    for (size_t i = 0; i < 4u; ++i) {
      out.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
  };
  auto push_str = [&](std::string_view s) {
    push_u32(static_cast<uint32_t>(s.size()));
    out.insert(out.end(), s.begin(), s.end());
  };
  push_u32(kDpiCkptMagic);
  push_u32(static_cast<uint32_t>(lib_paths_.size()));
  for (const std::string& p : lib_paths_) {
    push_str(p);
  }
  std::vector<std::string> scope_names;
  scope_names.reserve(scope_handles_.size());
  for (const auto& [name, sc] : scope_handles_) {
    (void)sc;
    scope_names.push_back(name);
  }
  std::ranges::sort(scope_names);
  push_u32(static_cast<uint32_t>(scope_names.size()));
  for (const std::string& sn : scope_names) {
    push_str(sn);
  }
  std::vector<std::string> builtin_names;
  builtin_names.reserve(builtins_.size());
  for (const auto& [name, fn] : builtins_) {
    (void)fn;
    builtin_names.push_back(name);
  }
  std::ranges::sort(builtin_names);
  push_u32(static_cast<uint32_t>(builtin_names.size()));
  for (const std::string& bn : builtin_names) {
    push_str(bn);
  }
  return out;
}

Status DpiRuntime::RestoreMetadata(std::span<const uint8_t> data) {
  size_t pos = 0;
  auto read_u32 = [&](uint32_t& out) -> bool {
    if (pos + 4u > data.size()) {
      return false;
    }
    out = 0;
    for (size_t i = 0; i < 4u; ++i) {
      out |= static_cast<uint32_t>(data[pos++]) << (i * 8u);
    }
    return true;
  };
  auto read_str = [&](std::string& out) -> bool {
    uint32_t len = 0;
    if (!read_u32(len) || len > data.size() - pos) {
      return false;
    }
    out.assign(reinterpret_cast<const char*>(data.data() + pos), len);
    pos += len;
    return true;
  };
  uint32_t magic = 0;
  uint32_t nlibs = 0;
  if (!read_u32(magic) || magic != kDpiCkptMagic || !read_u32(nlibs) ||
      nlibs > (data.size() - pos) / 4u) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid DPI checkpoint metadata"));
  }

  std::vector<std::filesystem::path> libs_to_load;
  for (uint32_t i = 0; i < nlibs; ++i) {
    std::string lp;
    if (!read_str(lp)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated DPI library path"));
    }
    if (HasUnsafePathSyntax(lp)) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("rejected unsafe DPI library path '{}' in checkpoint", lp)));
    }
    if (MatchesPreloadedLibrary(lp, lib_paths_)) {
      continue;
    }
    if (trusted_ckpt_lib_dirs_.empty()) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo,
          fmt::format("refusing to dynamically load untrusted DPI library '{}' from checkpoint; "
                      "pre-load via -sv_lib or allowlist a trusted directory",
                      lp)));
    }
    std::error_code ec;
    const std::filesystem::path canon_lp = std::filesystem::canonical(lp, ec);
    if (ec || !std::filesystem::is_regular_file(canon_lp, ec)) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("DPI library '{}' required by checkpoint not found", lp)));
    }
    const bool allowed = std::ranges::any_of(
        trusted_ckpt_lib_dirs_,
        [&](const std::filesystem::path& dir) { return IsPathWithinTrustedDir(canon_lp, dir); });
    if (!allowed) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo,
          fmt::format("refusing to load DPI library '{}' outside trusted checkpoint directories",
                      lp)));
    }
    libs_to_load.push_back(canon_lp);
  }

  uint32_t nscopes = 0;
  if (!read_u32(nscopes) || nscopes > (data.size() - pos) / 4u) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated DPI scope metadata"));
  }
  std::vector<std::string> parsed_scopes;
  parsed_scopes.reserve(nscopes);
  for (uint32_t i = 0; i < nscopes; ++i) {
    std::string sn;
    if (!read_str(sn)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated DPI scope name"));
    }
    parsed_scopes.push_back(std::move(sn));
  }
  if (pos < data.size()) {
    uint32_t nbuiltins = 0;
    if (!read_u32(nbuiltins) || nbuiltins > (data.size() - pos) / 4u) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated DPI builtin metadata"));
    }
    for (uint32_t i = 0; i < nbuiltins; ++i) {
      std::string bn;
      if (!read_str(bn)) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated DPI builtin name"));
      }
    }
  }

  for (const std::filesystem::path& lib_p : libs_to_load) {
    SVPP_RETURN_IF_ERROR(LoadLibrary(lib_p));
  }
  for (const std::string& sn : parsed_scopes) {
    if (!scope_handles_.contains(sn)) {
      scope_handles_.emplace(sn, scopes_.RegisterScope(sn));
    }
  }
  scopes_.Activate();
  return OkStatus();
}

}  // namespace svpp::dpi
