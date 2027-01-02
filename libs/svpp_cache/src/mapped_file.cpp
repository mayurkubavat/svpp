#include <fmt/format.h>

#include <cstdint>
#include <filesystem>
#include <limits>
#include <utility>

#include "svpp/cache/cas_store.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#endif

namespace svpp::cache {

MappedFile::~MappedFile() noexcept {
  Reset();
}

MappedFile::MappedFile(MappedFile&& other) noexcept
    : data_(std::exchange(other.data_, nullptr)),
      size_(std::exchange(other.size_, 0)),
      view_offset_(std::exchange(other.view_offset_, 0)),
      is_open_(std::exchange(other.is_open_, false)) {}

MappedFile& MappedFile::operator=(MappedFile&& other) noexcept {
  if (this != &other) {
    Reset();
    data_ = std::exchange(other.data_, nullptr);
    size_ = std::exchange(other.size_, 0);
    view_offset_ = std::exchange(other.view_offset_, 0);
    is_open_ = std::exchange(other.is_open_, false);
  }
  return *this;
}

void MappedFile::Reset() noexcept {
  if (data_ != nullptr && size_ > 0) {
#ifdef _WIN32
    (void)::UnmapViewOfFile(data_);
#else
    (void)::munmap(const_cast<uint8_t*>(data_), size_);
#endif
  }
  data_ = nullptr;
  size_ = 0;
  view_offset_ = 0;
  is_open_ = false;
}

Result<MappedFile> MappedFile::OpenReadOnly(const std::filesystem::path& path) {
#ifdef _WIN32
  const HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    const DWORD err = ::GetLastError();
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open '{}' for mapping (win32 error {})",
                                                path.string(), static_cast<unsigned long>(err))));
  }

  if (::GetFileType(file) != FILE_TYPE_DISK) {
    (void)::CloseHandle(file);
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("cannot map non-disk file '{}'", path.string())));
  }

  LARGE_INTEGER file_size{};
  if (::GetFileSizeEx(file, &file_size) == 0 || file_size.QuadPart < 0) {
    const DWORD err = ::GetLastError();
    (void)::CloseHandle(file);
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to query size of '{}' (win32 error {})",
                                                path.string(), static_cast<unsigned long>(err))));
  }

  const auto byte_size = static_cast<uint64_t>(file_size.QuadPart);
  if (byte_size == 0) {
    (void)::CloseHandle(file);
    MappedFile out;
    out.is_open_ = true;
    return out;
  }

  if (byte_size > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
    (void)::CloseHandle(file);
    return std::unexpected(Error::Make(
        ErrorCode::kResourceLimit,
        fmt::format("file '{}' ({} bytes) exceeds addressable size_t", path.string(), byte_size)));
  }

  const HANDLE mapping = ::CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
  (void)::CloseHandle(file);
  if (mapping == nullptr) {
    const DWORD err = ::GetLastError();
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("CreateFileMappingW failed for '{}' (win32 error {})",
                                    path.string(), static_cast<unsigned long>(err))));
  }

  const void* view = ::MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
  (void)::CloseHandle(mapping);
  if (view == nullptr) {
    const DWORD err = ::GetLastError();
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("MapViewOfFile failed for '{}' (win32 error {})",
                                                path.string(), static_cast<unsigned long>(err))));
  }

  MappedFile out;
  out.data_ = static_cast<const uint8_t*>(view);
  out.size_ = static_cast<size_t>(byte_size);
  out.is_open_ = true;
  return out;
#else
#ifdef O_CLOEXEC
  const int flags = O_RDONLY | O_NONBLOCK | O_CLOEXEC;
#else
  const int flags = O_RDONLY | O_NONBLOCK;
#endif
  const int fd = ::open(path.c_str(), flags);
  if (fd < 0) {
    const int err = errno;
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        fmt::format("failed to open '{}' for mapping: {}", path.string(), std::strerror(err))));
  }

  struct stat st{};
  if (::fstat(fd, &st) != 0) {
    const int err = errno;
    (void)::close(fd);
    return std::unexpected(
        Error::Make(ErrorCode::kIo,
                    fmt::format("fstat failed for '{}': {}", path.string(), std::strerror(err))));
  }

  if (!S_ISREG(st.st_mode)) {
    (void)::close(fd);
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("cannot map non-regular file '{}'", path.string())));
  }

  if (st.st_size < 0) {
    (void)::close(fd);
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("invalid negative file size for '{}'", path.string())));
  }

  const auto byte_size = static_cast<uint64_t>(st.st_size);
  if (byte_size == 0) {
    (void)::close(fd);
    MappedFile out;
    out.is_open_ = true;
    return out;
  }

  if (byte_size > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
    (void)::close(fd);
    return std::unexpected(Error::Make(
        ErrorCode::kResourceLimit,
        fmt::format("file '{}' ({} bytes) exceeds addressable size_t", path.string(), byte_size)));
  }

  void* mapped = ::mmap(nullptr, static_cast<size_t>(byte_size), PROT_READ, MAP_PRIVATE, fd, 0);
  const int mmap_err = errno;
  (void)::close(fd);
  if (mapped == MAP_FAILED) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        fmt::format("mmap failed for '{}': {}", path.string(), std::strerror(mmap_err))));
  }

  MappedFile out;
  out.data_ = static_cast<const uint8_t*>(mapped);
  out.size_ = static_cast<size_t>(byte_size);
  out.is_open_ = true;
  return out;
#endif
}

}  // namespace svpp::cache
