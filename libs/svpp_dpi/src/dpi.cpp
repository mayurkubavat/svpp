#include "svpp/dpi/dpi.hpp"

#include <dlfcn.h>
#include <fmt/format.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <unordered_map>

namespace svpp::dpi {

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

#if defined(__clang__)
__attribute__((no_sanitize("function")))
#endif
uint64_t InvokeCAbi64(void* sym, size_t nargs, const std::array<uintptr_t, 6>& a) {
  switch (nargs) {
    case 0:
      return reinterpret_cast<uint64_t (*)()>(sym)();
    case 1:
      return reinterpret_cast<uint64_t (*)(uintptr_t)>(sym)(a[0]);
    case 2:
      return reinterpret_cast<uint64_t (*)(uintptr_t, uintptr_t)>(sym)(a[0], a[1]);
    case 3:
      return reinterpret_cast<uint64_t (*)(uintptr_t, uintptr_t, uintptr_t)>(sym)(a[0], a[1], a[2]);
    case 4:
      return reinterpret_cast<uint64_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t)>(sym)(
          a[0], a[1], a[2], a[3]);
    case 5:
      return reinterpret_cast<uint64_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t)>(
          sym)(a[0], a[1], a[2], a[3], a[4]);
    default:
      return reinterpret_cast<uint64_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                                           uintptr_t)>(sym)(a[0], a[1], a[2], a[3], a[4], a[5]);
  }
}

#if defined(__clang__)
__attribute__((no_sanitize("function")))
#endif
void InvokeCAbiVoid(void* sym, size_t nargs, const std::array<uintptr_t, 6>& a) {
  switch (nargs) {
    case 0:
      reinterpret_cast<void (*)()>(sym)();
      return;
    case 1:
      reinterpret_cast<void (*)(uintptr_t)>(sym)(a[0]);
      return;
    case 2:
      reinterpret_cast<void (*)(uintptr_t, uintptr_t)>(sym)(a[0], a[1]);
      return;
    case 3:
      reinterpret_cast<void (*)(uintptr_t, uintptr_t, uintptr_t)>(sym)(a[0], a[1], a[2]);
      return;
    case 4:
      reinterpret_cast<void (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t)>(sym)(a[0], a[1], a[2],
                                                                                  a[3]);
      return;
    case 5:
      reinterpret_cast<void (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t)>(sym)(
          a[0], a[1], a[2], a[3], a[4]);
      return;
    default:
      reinterpret_cast<void (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t)>(
          sym)(a[0], a[1], a[2], a[3], a[4], a[5]);
      return;
  }
}

}  // namespace

std::vector<svLogicVecVal> Logic4ToSvLogicVec(const Logic4& v) {
  const auto val = v.ValWords();
  const auto xz = v.XzWords();
  std::vector<svLogicVecVal> out(val.size());
  for (size_t i = 0; i < val.size(); ++i) {
    // IEEE 1800 §35.5.5:
    //   0: bval=0, aval=0  (svpp: xz=0, val=0)
    //   1: bval=0, aval=1  (svpp: xz=0, val=1)
    //   Z: bval=1, aval=0  (svpp: xz=1, val=1) -> aval = val ^ xz = 0
    //   X: bval=1, aval=1  (svpp: xz=1, val=0) -> aval = val ^ xz = 1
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
  RetainDpiAbiSymbols();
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

// =============================================================================
// Live DPI-C Runtime (`DpiRuntime` <-> `svpp::sim::Kernel`)
// =============================================================================

DpiRuntime::~DpiRuntime() {
  Detach();
}

void DpiRuntime::RegisterBuiltinHandler(std::string c_name, BuiltinHandler handler) {
  builtins_.insert_or_assign(std::move(c_name), std::move(handler));
}

Status DpiRuntime::LoadLibrary(const std::filesystem::path& path) {
  SVPP_ASSIGN_OR_RETURN(DpiLibrary lib, DpiLibrary::Open(path));
  libs_.push_back(std::move(lib));
  return OkStatus();
}

void DpiRuntime::Attach(const ir::SimDesign& design, sim::Kernel& kernel) {
  RetainDpiAbiSymbols();
  kernel_ = &kernel;
  scope_handles_.clear();
  for (const ir::SimScope& sc : design.scopes) {
    scope_handles_.emplace(sc.full_path, scopes_.RegisterScope(sc.full_path));
  }
  scopes_.Activate();

  for (const ir::SimDpiExport& exp : design.dpi_exports) {
    const uint32_t sub_id = exp.subprogram_id;
    RegisterExportCallback(exp.c_name, [&kernel, &design, sub_id](int64_t arg) -> int64_t {
      std::vector<Logic4> sv_args;
      if (sub_id < design.subprograms.size() && !design.subprograms[sub_id].args.empty()) {
        const auto& a0 = design.subprograms[sub_id].args[0];
        sv_args.push_back(Logic4::FromI64(a0.width, arg, a0.is_signed));
      }
      auto res = kernel.InvokeSubprogram(sub_id, std::move(sv_args));
      if (!res.has_value()) {
        return 0;
      }
      return static_cast<int64_t>(res->Resize(64, res->IsSigned()).ToU64().value_or(0));
    });
  }

  kernel.SetDpiDispatcher(this);
}

void DpiRuntime::Detach() {
  if (kernel_ != nullptr) {
    kernel_->SetDpiDispatcher(nullptr);
    kernel_ = nullptr;
  }
  ClearExportCallbacks();
  scopes_.Deactivate();
}

Result<void*> DpiRuntime::ResolveImportSymbol(std::string_view c_name) const {
  for (const DpiLibrary& lib : libs_) {
    if (auto sym = lib.LookupSymbol(c_name); sym.has_value()) {
      return *sym;
    }
  }
  return std::unexpected(Error::Make(
      ErrorCode::kRuntime,
      fmt::format("DPI-C import symbol '{}' not found in any loaded -sv_lib library", c_name)));
}

Result<sim::DpiArgVal> DpiRuntime::CallImport(const ir::SimSubprogram& sub,
                                              std::string_view scope_path,
                                              std::vector<sim::DpiArgVal>& args) {
  if (const auto bit = builtins_.find(sub.dpi_c_name); bit != builtins_.end()) {
    return bit->second(scope_path, args);
  }
  if (sub.args.size() > 6u) {
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime,
                    fmt::format("DPI-C import '{}' exceeds 6-argument marshaling limit (got {})",
                                sub.dpi_c_name, sub.args.size())));
  }
  SVPP_ASSIGN_OR_RETURN(void* sym, ResolveImportSymbol(sub.dpi_c_name));

  svScope prev_scope = svGetScope();
  if (!scope_path.empty()) {
    if (const auto sit = scope_handles_.find(std::string(scope_path));
        sit != scope_handles_.end()) {
      svSetScope(sit->second);
    }
  }

  // Backing storage for pointer arguments (`svLogicVecVal*`, `svBitVecVal*`, `int32_t*`, etc.).
  struct ArgStorage {
    std::vector<svLogicVecVal> logic_vec;
    std::vector<svBitVecVal> bit_vec;
    int32_t i32 = 0;
    uint32_t u32 = 0;
    int64_t i64 = 0;
    const char* cstr = nullptr;
  };
  std::vector<ArgStorage> storage(sub.args.size());
  std::array<uintptr_t, 6> raw_args{};

  for (size_t i = 0; i < sub.args.size(); ++i) {
    const ir::SubprogramArgMeta& meta = sub.args[i];
    const sim::DpiArgVal& av = args[i];
    const bool is_out = (meta.dir != ir::ArgDir::kInput);

    switch (meta.dpi_type) {
      case ir::DpiTypeKind::kLogicVec: {
        storage[i].logic_vec = Logic4ToSvLogicVec(av.bits.Resize(meta.width, meta.is_signed));
        if (storage[i].logic_vec.empty()) {
          storage[i].logic_vec.push_back(svLogicVecVal{.aval = 0u, .bval = 0u});
        }
        raw_args[i] = reinterpret_cast<uintptr_t>(storage[i].logic_vec.data());
        break;
      }
      case ir::DpiTypeKind::kBitVec: {
        const Logic4 two = av.bits.Resize(meta.width, meta.is_signed).ToTwoState();
        const auto vw = two.ValWords();
        storage[i].bit_vec.assign(vw.begin(), vw.end());
        if (storage[i].bit_vec.empty()) {
          storage[i].bit_vec.push_back(0u);
        }
        raw_args[i] = reinterpret_cast<uintptr_t>(storage[i].bit_vec.data());
        break;
      }
      case ir::DpiTypeKind::kString: {
        storage[i].cstr = av.str.c_str();
        raw_args[i] = is_out ? reinterpret_cast<uintptr_t>(&storage[i].cstr)
                             : reinterpret_cast<uintptr_t>(storage[i].cstr);
        break;
      }
      case ir::DpiTypeKind::kInt64:
      case ir::DpiTypeKind::kReal: {
        storage[i].i64 =
            static_cast<int64_t>(av.bits.Resize(64, meta.is_signed).ToU64().value_or(0));
        raw_args[i] = is_out ? reinterpret_cast<uintptr_t>(&storage[i].i64)
                             : static_cast<uintptr_t>(storage[i].i64);
        break;
      }
      case ir::DpiTypeKind::kUint32: {
        storage[i].u32 = static_cast<uint32_t>(av.bits.ToU64().value_or(0));
        raw_args[i] = is_out ? reinterpret_cast<uintptr_t>(&storage[i].u32)
                             : static_cast<uintptr_t>(storage[i].u32);
        break;
      }
      case ir::DpiTypeKind::kChandle: {
        storage[i].i64 = static_cast<int64_t>(av.bits.Resize(64, false).ToU64().value_or(0));
        raw_args[i] = is_out ? reinterpret_cast<uintptr_t>(&storage[i].i64)
                             : static_cast<uintptr_t>(storage[i].i64);
        break;
      }
      case ir::DpiTypeKind::kVoid:
      case ir::DpiTypeKind::kInt32: {
        storage[i].i32 =
            static_cast<int32_t>(av.bits.Resize(32, meta.is_signed).ToU64().value_or(0));
        raw_args[i] = is_out ? reinterpret_cast<uintptr_t>(&storage[i].i32)
                             : static_cast<uintptr_t>(static_cast<intptr_t>(storage[i].i32));
        break;
      }
    }
  }

  sim::DpiArgVal ret;
  if (sub.returns_void || sub.return_dpi_type == ir::DpiTypeKind::kVoid) {
    InvokeCAbiVoid(sym, sub.args.size(), raw_args);
    ret.bits = Logic4::Zero(1);
  } else {
    const uint64_t raw_ret = InvokeCAbi64(sym, sub.args.size(), raw_args);
    if (sub.return_dpi_type == ir::DpiTypeKind::kString) {
      // NOLINTNEXTLINE(performance-no-int-to-ptr)
      const auto* s = reinterpret_cast<const char*>(static_cast<uintptr_t>(raw_ret));
      ret.is_string = true;
      ret.str = (s != nullptr) ? std::string(s) : std::string{};
      ret.bits = Logic4::Zero(1);
    } else if (sub.return_dpi_type == ir::DpiTypeKind::kInt64 ||
               sub.return_dpi_type == ir::DpiTypeKind::kChandle) {
      ret.bits = Logic4::FromU64(sub.return_width, raw_ret, sub.return_signed);
    } else {
      const auto v32 = static_cast<int32_t>(raw_ret & 0xFFFF'FFFFu);
      ret.bits = sub.return_signed
                     ? Logic4::FromI64(sub.return_width, v32, true)
                     : Logic4::FromU64(sub.return_width, raw_ret & 0xFFFF'FFFFu, false);
    }
  }

  svSetScope(prev_scope);

  // Marshal `output`/`inout` arguments back into `args`.
  for (size_t i = 0; i < sub.args.size(); ++i) {
    const ir::SubprogramArgMeta& meta = sub.args[i];
    if (meta.dir == ir::ArgDir::kInput) {
      continue;
    }
    switch (meta.dpi_type) {
      case ir::DpiTypeKind::kLogicVec:
        args[i].bits = SvLogicVecToLogic4(storage[i].logic_vec.data(), meta.width, meta.is_signed);
        break;
      case ir::DpiTypeKind::kBitVec: {
        std::vector<uint32_t> xz(storage[i].bit_vec.size(), 0u);
        args[i].bits =
            Logic4::FromPlanes(meta.width, meta.is_signed, storage[i].bit_vec, std::move(xz));
        break;
      }
      case ir::DpiTypeKind::kString:
        args[i].is_string = true;
        args[i].str = (storage[i].cstr != nullptr) ? std::string(storage[i].cstr) : std::string{};
        break;
      case ir::DpiTypeKind::kInt64:
      case ir::DpiTypeKind::kReal:
      case ir::DpiTypeKind::kChandle:
        args[i].bits = Logic4::FromI64(meta.width, storage[i].i64, meta.is_signed);
        break;
      case ir::DpiTypeKind::kUint32:
        args[i].bits = Logic4::FromU64(meta.width, storage[i].u32, false);
        break;
      case ir::DpiTypeKind::kVoid:
      case ir::DpiTypeKind::kInt32:
        args[i].bits = Logic4::FromI64(meta.width, storage[i].i32, meta.is_signed);
        break;
    }
  }
  return ret;
}

void RetainDpiAbiSymbols() noexcept {
  static volatile uintptr_t anchor = 0;
  anchor ^= reinterpret_cast<uintptr_t>(&svDpiVersion);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetScope);
  anchor ^= reinterpret_cast<uintptr_t>(&svSetScope);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetNameFromScope);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetScopeFromName);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutUserData);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetUserData);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetBitselBit);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetBitselLogic);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutBitselBit);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutBitselLogic);
  anchor ^= reinterpret_cast<uintptr_t>(&svpp_dpi_invoke_export);
}

}  // namespace svpp::dpi

// =============================================================================
// Standard IEEE 1800-2023 Annex I C ABI (`svdpi.h`)
// =============================================================================

extern "C" {

const char* svDpiVersion(void) {
  return "1800-2023";
}

svScope svGetScope(void) {
  return svpp::dpi::State().current_scope;
}

svScope svSetScope(const svScope scope) {
  svScope prev = svpp::dpi::State().current_scope;
  svpp::dpi::State().current_scope = scope;
  return prev;
}

const char* svGetNameFromScope(const svScope scope) {
  const auto it = svpp::dpi::State().name_by_scope.find(scope);
  return (it != svpp::dpi::State().name_by_scope.end()) ? it->second.c_str() : "";
}

svScope svGetScopeFromName(const char* scopeName) {
  if (scopeName == nullptr) {
    return nullptr;
  }
  const auto it = svpp::dpi::State().scope_by_name.find(scopeName);
  return (it != svpp::dpi::State().scope_by_name.end()) ? it->second : nullptr;
}

int svPutUserData(const svScope scope, void* userKey, void* userData) {
  if (scope == nullptr || userKey == nullptr) {
    return -1;
  }
  svpp::dpi::State().user_data[scope][userKey] = userData;
  return 0;
}

void* svGetUserData(const svScope scope, void* userKey) {
  const auto sit = svpp::dpi::State().user_data.find(scope);
  if (sit == svpp::dpi::State().user_data.end()) {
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

int64_t svpp_dpi_invoke_export(const char* name, int64_t arg) {
  if (name == nullptr) {
    return 0;
  }
  auto res = svpp::dpi::InvokeExportCallback(name, arg);
  return res.has_value() ? *res : 0;
}

}  // extern "C"
