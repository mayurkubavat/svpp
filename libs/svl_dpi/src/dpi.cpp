#include "svl/dpi/dpi.hpp"

#include <dlfcn.h>
#include <fmt/format.h>

#include <memory>
#include <unordered_map>

namespace svl::dpi {

namespace {

struct ActiveDpiState {
  svScope current_scope = nullptr;
  std::unordered_map<std::string, svScope> scope_by_name;
  std::unordered_map<svScope, std::string> name_by_scope;
  std::unordered_map<svScope, std::unordered_map<void*, void*>> user_data;
  std::unordered_map<std::string, ExportCallback> exports;
};

ActiveDpiState& State() {
  static thread_local ActiveDpiState st;
  return st;
}

}  // namespace

std::vector<svLogicVecVal> Logic4ToSvLogicVec(const Logic4& v) {
  const auto val = v.ValWords();
  const auto xz = v.XzWords();
  std::vector<svLogicVecVal> out(val.size());
  for (size_t i = 0; i < val.size(); ++i) {
    // IEEE 1800 §35.5.5:
    //   0: bval=0, aval=0  (svl: xz=0, val=0)
    //   1: bval=0, aval=1  (svl: xz=0, val=1)
    //   Z: bval=1, aval=0  (svl: xz=1, val=1) -> aval = val ^ xz = 0
    //   X: bval=1, aval=1  (svl: xz=1, val=0) -> aval = val ^ xz = 1
    out[i].aval = val[i] ^ xz[i];
    out[i].bval = xz[i];
  }
  return out;
}

Logic4 SvLogicVecToLogic4(const svLogicVecVal* vec, uint32_t width, bool is_signed) {
  const size_t nwords = (width + 31u) / 32u;
  std::vector<uint32_t> val(nwords, 0u);
  std::vector<uint32_t> xz(nwords, 0u);
  if (vec != nullptr) {
    for (size_t i = 0; i < nwords; ++i) {
      xz[i] = vec[i].bval;
      val[i] = vec[i].aval ^ vec[i].bval;
    }
  }
  return Logic4::FromPlanes(width, is_signed, std::move(val), std::move(xz));
}

DpiLibrary::~DpiLibrary() {
  if (handle_ != nullptr) {
    ::dlclose(handle_);
    handle_ = nullptr;
  }
}

DpiLibrary::DpiLibrary(DpiLibrary&& other) noexcept : handle_(other.handle_) {
  other.handle_ = nullptr;
}

DpiLibrary& DpiLibrary::operator=(DpiLibrary&& other) noexcept {
  if (this != &other) {
    if (handle_ != nullptr) {
      ::dlclose(handle_);
    }
    handle_ = other.handle_;
    other.handle_ = nullptr;
  }
  return *this;
}

Result<DpiLibrary> DpiLibrary::Open(const std::filesystem::path& path) {
  void* h = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (h == nullptr) {
    const char* err = ::dlerror();
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("dlopen('{}') failed: {}", path.string(),
                                                err != nullptr ? err : "unknown error")));
  }
  DpiLibrary lib;
  lib.handle_ = h;
  return lib;
}

Result<void*> DpiLibrary::LookupRaw(std::string_view symbol) const {
  if (handle_ == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kRuntime, "DPI library is not open"));
  }
  const std::string sym(symbol);
  void* ptr = ::dlsym(handle_, sym.c_str());
  if (ptr == nullptr) {
    const char* err = ::dlerror();
    return std::unexpected(Error::Make(
        ErrorCode::kRuntime,
        fmt::format("dlsym('{}') failed: {}", sym, err != nullptr ? err : "not found")));
  }
  return ptr;
}

DpiScopeTable::~DpiScopeTable() {
  Deactivate();
}

svScope DpiScopeTable::RegisterScope(std::string full_path) {
  auto entry = std::make_unique<ScopeEntry>();
  entry->name = std::move(full_path);
  svScope handle = entry.get();
  State().scope_by_name[entry->name] = handle;
  State().name_by_scope[handle] = entry->name;
  scopes_.push_back(std::move(entry));
  return handle;
}

void DpiScopeTable::Activate() {
  for (const auto& s : scopes_) {
    svScope h = s.get();
    State().scope_by_name[s->name] = h;
    State().name_by_scope[h] = s->name;
  }
}

void DpiScopeTable::Deactivate() {
  for (const auto& s : scopes_) {
    svScope h = s.get();
    State().scope_by_name.erase(s->name);
    State().name_by_scope.erase(h);
    State().user_data.erase(h);
    if (State().current_scope == h) {
      State().current_scope = nullptr;
    }
  }
}

void RegisterExportCallback(std::string name, ExportCallback cb) {
  State().exports.insert_or_assign(std::move(name), std::move(cb));
}

Result<int64_t> InvokeExportCallback(std::string_view name, int64_t arg) {
  const auto it = State().exports.find(std::string(name));
  if (it == State().exports.end()) {
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime, fmt::format("unknown DPI export '{}'", name)));
  }
  return it->second(arg);
}

void ClearExportCallbacks() {
  State().exports.clear();
}

}  // namespace svl::dpi

// =============================================================================
// Standard IEEE 1800-2023 Annex I C ABI (`svdpi.h`)
// =============================================================================

extern "C" {

const char* svDpiVersion(void) {
  return "1800-2023";
}

svScope svGetScope(void) {
  return svl::dpi::State().current_scope;
}

svScope svSetScope(const svScope scope) {
  svScope prev = svl::dpi::State().current_scope;
  svl::dpi::State().current_scope = scope;
  return prev;
}

const char* svGetNameFromScope(const svScope scope) {
  const auto it = svl::dpi::State().name_by_scope.find(scope);
  return (it != svl::dpi::State().name_by_scope.end()) ? it->second.c_str() : "";
}

svScope svGetScopeFromName(const char* scopeName) {
  if (scopeName == nullptr) {
    return nullptr;
  }
  const auto it = svl::dpi::State().scope_by_name.find(scopeName);
  return (it != svl::dpi::State().scope_by_name.end()) ? it->second : nullptr;
}

int svPutUserData(const svScope scope, void* userKey, void* userData) {
  if (scope == nullptr || userKey == nullptr) {
    return -1;
  }
  svl::dpi::State().user_data[scope][userKey] = userData;
  return 0;
}

void* svGetUserData(const svScope scope, void* userKey) {
  const auto sit = svl::dpi::State().user_data.find(scope);
  if (sit == svl::dpi::State().user_data.end()) {
    return nullptr;
  }
  const auto kit = sit->second.find(userKey);
  return (kit != sit->second.end()) ? kit->second : nullptr;
}

svBit svGetBitselBit(const svBitVecVal* s, int i) {
  if (s == nullptr || i < 0) {
    return 0;
  }
  const auto idx = static_cast<uint32_t>(i);
  return static_cast<svBit>((s[idx / 32u] >> (idx % 32u)) & 1u);
}

svLogic svGetBitselLogic(const svLogicVecVal* s, int i) {
  if (s == nullptr || i < 0) {
    return sv_x;
  }
  const auto idx = static_cast<uint32_t>(i);
  const uint32_t a = (s[idx / 32u].aval >> (idx % 32u)) & 1u;
  const uint32_t b = (s[idx / 32u].bval >> (idx % 32u)) & 1u;
  return static_cast<svLogic>((b << 1u) | a);
}

void svPutBitselBit(svBitVecVal* d, int i, svBit s) {
  if (d == nullptr || i < 0) {
    return;
  }
  const auto idx = static_cast<uint32_t>(i);
  const uint32_t mask = 1u << (idx % 32u);
  if ((s & 1u) != 0u) {
    d[idx / 32u] |= mask;
  } else {
    d[idx / 32u] &= ~mask;
  }
}

void svPutBitselLogic(svLogicVecVal* d, int i, svLogic s) {
  if (d == nullptr || i < 0) {
    return;
  }
  const auto idx = static_cast<uint32_t>(i);
  const uint32_t mask = 1u << (idx % 32u);
  if ((s & 1u) != 0u) {
    d[idx / 32u].aval |= mask;
  } else {
    d[idx / 32u].aval &= ~mask;
  }
  if ((s & 2u) != 0u) {
    d[idx / 32u].bval |= mask;
  } else {
    d[idx / 32u].bval &= ~mask;
  }
}

}  // extern "C"
