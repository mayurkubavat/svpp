// =============================================================================
// libs/svpp_dpi/src/dpi.cpp — IEEE 1800-2023 §35 DPI-C Runtime & Scope ABI
// =============================================================================
//
// @file dpi.cpp
// @brief Implements 4-state/2-state DPI vector marshaling, dynamic shared
//        library loading (`DpiLibrary`), hierarchical scope management,
//        `DpiRuntime`, and core `extern "C"` `svdpi.h` entry points.
//
// Invariants:
//   - `RestoreMetadata()` validates library existence cleanly, loads missing
//     shared libraries, and parses all serialized scope and builtin sections.
//   - All C->SV export entry points guard active thread-local `svScope` via
//     `detail::ScopedDpiScopeGuard`.
// =============================================================================

#include "svpp/dpi/dpi.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#ifdef LoadLibrary
#undef LoadLibrary
#endif
#else
#include <dlfcn.h>
#endif
#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>

#include "dpi_internal.hpp"
#include "svpp/base/fs_util.hpp"

namespace svpp::dpi {

namespace {

struct ActiveDpiState {
  std::mutex mu;
  std::unordered_map<std::string, svScope> scope_by_name;
  std::unordered_map<svScope, std::string> name_by_scope;
  std::unordered_map<svScope, std::unordered_map<void*, void*>> user_data;
  std::unordered_map<std::string, ExportCallback> exports;
  std::unordered_map<svScope, std::unordered_map<std::string, ExportFullEntry>> scoped_exports;
  std::unordered_map<std::string, ExportFullEntry> default_exports;
};

thread_local ActiveDpiState* g_fiber_dpi_state = nullptr;
thread_local svScope g_current_dpi_scope = nullptr;

ActiveDpiState& State() {
  if (g_fiber_dpi_state != nullptr) {
    return *g_fiber_dpi_state;
  }
  static thread_local ActiveDpiState st;
  return st;
}

std::optional<ExportFullEntry> FindScopedExport(std::string_view name) {
  auto& st = State();
  std::scoped_lock lk(st.mu);
  const std::string key(name);
  if (g_current_dpi_scope != nullptr) {
    if (const auto sit = st.scoped_exports.find(g_current_dpi_scope);
        sit != st.scoped_exports.end()) {
      if (const auto eit = sit->second.find(key); eit != sit->second.end()) {
        return eit->second;
      }
    }
  }
  if (const auto dit = st.default_exports.find(key); dit != st.default_exports.end()) {
    return dit->second;
  }
  return std::nullopt;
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
  const size_t nwords = std::max<size_t>(1u, (static_cast<size_t>(width) + 31u) / 32u);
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

std::vector<svBitVecVal> Logic4ToSvBitVec(const Logic4& v) {
  const Logic4 two = v.ToTwoState();
  const auto val = two.ValWords();
  return {val.begin(), val.end()};
}

Logic4 SvBitVecToLogic4(const svBitVecVal* vec, uint32_t width, bool is_signed) {
  const size_t nwords = std::max<size_t>(1u, (static_cast<size_t>(width) + 31u) / 32u);
  std::vector<uint32_t> val(nwords, 0u);
  std::vector<uint32_t> xz(nwords, 0u);
  if (vec != nullptr) {
    for (size_t i = 0; i < nwords; ++i) {
      val[i] = vec[i];
    }
  }
  return Logic4::FromPlanes(width, is_signed, std::move(val), std::move(xz));
}

DpiLibrary::~DpiLibrary() {
  if (handle_ != nullptr) {
#ifdef _WIN32
    ::FreeLibrary(static_cast<HMODULE>(handle_));
#else
    ::dlclose(handle_);
#endif
    handle_ = nullptr;
  }
}

DpiLibrary::DpiLibrary(DpiLibrary&& other) noexcept : handle_(other.handle_) {
  other.handle_ = nullptr;
}

DpiLibrary& DpiLibrary::operator=(DpiLibrary&& other) noexcept {
  if (this != &other) {
    if (handle_ != nullptr) {
#ifdef _WIN32
      ::FreeLibrary(static_cast<HMODULE>(handle_));
#else
      ::dlclose(handle_);
#endif
    }
    handle_ = other.handle_;
    other.handle_ = nullptr;
  }
  return *this;
}

Result<DpiLibrary> DpiLibrary::Open(const std::filesystem::path& path) {
  return Open(path, {});
}

Result<DpiLibrary> DpiLibrary::Open(const std::filesystem::path& path,
                                    std::span<const std::filesystem::path> search_roots) {
  RetainDpiAbiSymbols();
  auto try_open = [](const std::filesystem::path& cand, std::string& err_out) -> void* {
#ifdef _WIN32
    void* h = static_cast<void*>(::LoadLibraryW(cand.c_str()));
    if (h == nullptr) {
      err_out = fmt::format("LoadLibraryW('{}') failed (err={})", cand.string(), ::GetLastError());
    }
    return h;
#else
    void* h = ::dlopen(cand.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (h == nullptr) {
      const char* err = ::dlerror();
      err_out = fmt::format("dlopen('{}') failed: {}", cand.string(),
                            err != nullptr ? err : "unknown error");
    }
    return h;
#endif
  };

  const auto candidates = base::CollectSharedLibCandidates(path, search_roots);
  std::string last_err;
  bool tried_existing = false;
  for (const std::filesystem::path& cand : candidates) {
    std::error_code ec;
    if (!std::filesystem::exists(cand, ec)) {
      continue;
    }
    tried_existing = true;
    if (void* h = try_open(cand, last_err); h != nullptr) {
      DpiLibrary lib;
      lib.handle_ = h;
      return lib;
    }
  }
  if (!tried_existing) {
    if (void* h = try_open(path, last_err); h != nullptr) {
      DpiLibrary lib;
      lib.handle_ = h;
      return lib;
    }
  }
  return std::unexpected(Error::Make(
      ErrorCode::kIo, last_err.empty()
                          ? fmt::format("failed to open DPI library '{}'", path.string())
                          : std::move(last_err)));
}

Result<void*> DpiLibrary::LookupRaw(std::string_view symbol) const {
  if (handle_ == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kRuntime, "DPI library is not open"));
  }
  const std::string sym(symbol);
#ifdef _WIN32
  void* ptr = reinterpret_cast<void*>(::GetProcAddress(static_cast<HMODULE>(handle_), sym.c_str()));
  if (ptr == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime,
                    fmt::format("GetProcAddress('{}') failed (err={})", sym, ::GetLastError())));
  }
#else
  void* ptr = ::dlsym(handle_, sym.c_str());
  if (ptr == nullptr) {
    const char* err = ::dlerror();
    return std::unexpected(Error::Make(
        ErrorCode::kRuntime,
        fmt::format("dlsym('{}') failed: {}", sym, err != nullptr ? err : "not found")));
  }
#endif
  return ptr;
}

DpiScopeTable::~DpiScopeTable() {
  Deactivate();
}

svScope DpiScopeTable::RegisterScope(std::string full_path) {
  auto entry = std::make_unique<ScopeEntry>();
  entry->name = std::move(full_path);
  svScope handle = entry.get();
  {
    auto& st = State();
    std::scoped_lock lk(st.mu);
    st.scope_by_name[entry->name] = handle;
    st.name_by_scope[handle] = entry->name;
  }
  scopes_.push_back(std::move(entry));
  return handle;
}

void DpiScopeTable::Activate() {
  auto& st = State();
  std::scoped_lock lk(st.mu);
  for (const auto& s : scopes_) {
    svScope h = s.get();
    st.scope_by_name[s->name] = h;
    st.name_by_scope[h] = s->name;
  }
}

void DpiScopeTable::Deactivate() {
  auto& st = State();
  std::scoped_lock lk(st.mu);
  for (const auto& s : scopes_) {
    svScope h = s.get();
    st.scope_by_name.erase(s->name);
    st.name_by_scope.erase(h);
    st.user_data.erase(h);
    st.scoped_exports.erase(h);
    if (g_current_dpi_scope == h) {
      g_current_dpi_scope = nullptr;
    }
  }
}

void RegisterExportCallback(std::string name, ExportCallback cb) {
  auto& st = State();
  std::scoped_lock lk(st.mu);
  st.exports.insert_or_assign(std::move(name), std::move(cb));
}

void RegisterScopedExport(svScope scope, std::string name, ExportFullEntry entry) {
  auto& st = State();
  std::scoped_lock lk(st.mu);
  if (scope != nullptr) {
    st.scoped_exports[scope].insert_or_assign(name, entry);
  }
  st.default_exports.try_emplace(std::move(name), std::move(entry));
}

Result<int64_t> InvokeExportCallback(std::string_view name, int64_t arg) {
  detail::ScopedDpiScopeGuard scope_guard;
  if (const auto fe = FindScopedExport(name); fe.has_value() && fe->invoke) {
    std::vector<Logic4> sv_args;
    if (fe->sub != nullptr && !fe->sub->args.empty()) {
      const auto& a0 = fe->sub->args[0];
      sv_args.push_back(Logic4::FromI64(a0.width, arg, a0.is_signed));
    }
    SVPP_ASSIGN_OR_RETURN(Logic4 res, fe->invoke(sv_args));
    return static_cast<int64_t>(res.ToTwoState().Resize(64, res.IsSigned()).ToU64().value_or(0));
  }
  ExportCallback cb;
  {
    auto& st = State();
    std::scoped_lock lk(st.mu);
    const auto it = st.exports.find(std::string(name));
    if (it == st.exports.end()) {
      return std::unexpected(
          Error::Make(ErrorCode::kRuntime, fmt::format("unknown DPI export '{}'", name)));
    }
    cb = it->second;
  }
  return cb(arg);
}

Result<Logic4> InvokeExportFull(std::string_view name, std::vector<Logic4>& args) {
  detail::ScopedDpiScopeGuard scope_guard;
  const auto fe = FindScopedExport(name);
  if (!fe.has_value() || !fe->invoke) {
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime, fmt::format("unknown DPI export '{}'", name)));
  }
  return fe->invoke(args);
}

void ClearExportCallbacks() {
  auto& st = State();
  std::scoped_lock lk(st.mu);
  st.exports.clear();
  st.scoped_exports.clear();
  st.default_exports.clear();
}

// =============================================================================
// Live DPI-C Runtime (`DpiRuntime` <-> `svpp::sim::Kernel`)
// =============================================================================

DpiRuntime::~DpiRuntime() {
  DetachKernelAndRegistries();
  // Unload user DPI libraries before closing the global export symbol stub library they bind to.
  libs_.clear();
  export_stub_.reset();
}

void DpiRuntime::RegisterBuiltinHandler(std::string c_name, BuiltinHandler handler) {
  builtins_.insert_or_assign(std::move(c_name), std::move(handler));
}

void DpiRuntime::AddSearchRoot(std::filesystem::path root) {
  if (!root.empty()) {
    search_roots_.push_back(std::move(root));
  }
}

Status DpiRuntime::LoadLibrary(const std::filesystem::path& path) {
  return LoadLibrary(path, {});
}

Status DpiRuntime::LoadLibrary(const std::filesystem::path& path,
                               std::span<const std::filesystem::path> search_roots) {
  std::vector<std::filesystem::path> all_roots;
  all_roots.reserve(search_roots.size() + search_roots_.size());
  all_roots.insert(all_roots.end(), search_roots.begin(), search_roots.end());
  all_roots.insert(all_roots.end(), search_roots_.begin(), search_roots_.end());
  SVPP_ASSIGN_OR_RETURN(DpiLibrary lib, DpiLibrary::Open(path, all_roots));
  libs_.push_back(std::move(lib));
  lib_paths_.push_back(path.string());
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
    const ir::SimSubprogram* sub_ptr =
        (sub_id < design.subprograms.size()) ? &design.subprograms[sub_id] : nullptr;
    svScope exp_scope = nullptr;
    if (exp.scope.IsValid() && exp.scope.Index() < design.scopes.size()) {
      const std::string& spath = design.scopes[exp.scope.Index()].full_path;
      if (const auto sit = scope_handles_.find(spath); sit != scope_handles_.end()) {
        exp_scope = sit->second;
      }
    }

    ExportFullEntry entry{
        .subprogram_id = sub_id,
        .sub = sub_ptr,
        .invoke = [&kernel, sub_id](std::vector<Logic4>& sv_args) -> Result<Logic4> {
          return kernel.InvokeSubprogramFull(sub_id, sv_args);
        },
        .invoke_dpi = [&kernel, sub_id](std::vector<sim::DpiArgVal>& sv_args)
            -> Result<sim::DpiArgVal> { return kernel.InvokeSubprogramDpi(sub_id, sv_args); },
    };
    RegisterScopedExport(exp_scope, exp.c_name, std::move(entry));
    if (detail::RegisterExportShimSlot(exp.c_name) == nullptr) {
      fmt::print(stderr,
                 "warning: DPI-C direct export shim capacity ({}) exhausted while registering "
                 "'{}'; svpp_dpi_get_export_shim will return null (named "
                 "svpp_dpi_invoke_export remains available)\n",
                 detail::ExportShimCapacity(), exp.c_name);
    }
  }

  if (export_stub_ == nullptr && libs_.empty() && !design.dpi_exports.empty()) {
    (void)PrepareExportStubs(design);
  }

  kernel.SetDpiDispatcher(this);
}

void DpiRuntime::DetachKernelAndRegistries() {
  if (kernel_ != nullptr) {
    // Abort & join any suspended DPI task fibers BEFORE clearing exports, deactivating scopes,
    // or unloading shared libraries in `~DpiRuntime()`.
    kernel_->AbortAllDpiFibers();
    kernel_->SetDpiDispatcher(nullptr);
    kernel_ = nullptr;
  }
  ClearExportCallbacks();
  detail::ClearExportShimSlots();
  scopes_.Deactivate();
}

void DpiRuntime::Detach() {
  DetachKernelAndRegistries();
  if (libs_.empty()) export_stub_.reset();
}

Result<void*> DpiRuntime::ResolveImportSymbol(std::string_view c_name) const {
  for (const DpiLibrary& lib : libs_) {
    if (auto sym = lib.LookupSymbol(c_name); sym.has_value()) {
      return *sym;
    }
  }
  if (!c_name.empty()) {
    const std::string sym_name(c_name);
#ifdef _WIN32
    if (auto* p = reinterpret_cast<void*>(::GetProcAddress(::GetModuleHandleW(nullptr), sym_name.c_str())))
      return p;
    for (const wchar_t* mod_name : {L"ucrtbase.dll", L"ucrtbased.dll", L"msvcrt.dll"}) {
      if (HMODULE crt = ::GetModuleHandleW(mod_name); crt != nullptr)
        if (auto* p = reinterpret_cast<void*>(::GetProcAddress(crt, sym_name.c_str()))) return p;
    }
#else
    if (void* p = ::dlsym(RTLD_DEFAULT, sym_name.c_str()); p != nullptr) return p;
#endif
  }
  return std::unexpected(Error::Make(
      ErrorCode::kRuntime,
      fmt::format("DPI-C import symbol '{}' not found in loaded -sv_lib or default libc symbols",
                  c_name)));
}

Result<sim::DpiArgVal> DpiRuntime::CallImport(const ir::SimSubprogram& sub,
                                              std::string_view scope_path,
                                              std::vector<sim::DpiArgVal>& args) {
  svScope call_scope = nullptr;
  if (!scope_path.empty()) {
    if (const auto sit = scope_handles_.find(std::string(scope_path));
        sit != scope_handles_.end()) {
      call_scope = sit->second;
    }
  }
  detail::ScopedDpiScopeGuard scope_guard(call_scope);

  if (const auto bit = builtins_.find(sub.dpi_c_name); bit != builtins_.end()) {
    for (size_t i = 0u; i < sub.args.size() && i < args.size(); ++i) {
      if (args[i].is_open_array && args[i].open_array.has_flat_buf) {
        detail::UnmarshalCToFixedArray(sub.args[i],
                                       reinterpret_cast<const uint8_t*>(args[i].open_array.flat_buf.data()),
                                       args[i].open_array.flat_byte_size, args[i].open_array);
        args[i].open_array.has_flat_buf = false;
        args[i].open_array.flat_buf.clear();
        args[i].open_array.flat_byte_size = 0u;
      }
    }
    return bit->second(scope_path, args);
  }
  SVPP_ASSIGN_OR_RETURN(void* sym, ResolveImportSymbol(sub.dpi_c_name));
  return detail::InvokeNativeDpiImport(sym, sub, args);
}

std::unique_ptr<sim::DpiTaskFiberSession> DpiRuntime::StartImportTaskFiber(
    const ir::SimSubprogram& sub, std::string_view scope_path, std::vector<sim::DpiArgVal>& args,
    sim::DpiFiberYield& first_yield) {
  if (builtins_.contains(sub.dpi_c_name)) {
    return nullptr;
  }
  auto sym_res = ResolveImportSymbol(sub.dpi_c_name);
  if (!sym_res.has_value()) {
    first_yield.kind = sim::DpiFiberYield::Kind::kError;
    first_yield.error = std::move(sym_res).error();
    return nullptr;
  }
  svScope call_scope = nullptr;
  if (!scope_path.empty()) {
    if (const auto sit = scope_handles_.find(std::string(scope_path));
        sit != scope_handles_.end()) {
      call_scope = sit->second;
    }
  }
  return detail::StartNativeDpiTaskFiber(*sym_res, sub, call_scope, std::move(args), first_yield);
}

void* DpiRuntime::GetExportShim(std::string_view c_name) const noexcept {
  return detail::LookupExportShimSlot(c_name);
}

namespace detail {

std::optional<ExportFullEntry> FindScopedExportForAbi(std::string_view name) { return FindScopedExport(name); }
void* CaptureActiveDpiStatePtr() noexcept { return &State(); }
void BindFiberActiveDpiStatePtr(void* state_ptr) noexcept { g_fiber_dpi_state = static_cast<ActiveDpiState*>(state_ptr); }

}  // namespace detail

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
  anchor ^= reinterpret_cast<uintptr_t>(&svpp_dpi_invoke_export_args);
  anchor ^= reinterpret_cast<uintptr_t>(&svpp_dpi_invoke_export_logic);
  anchor ^= reinterpret_cast<uintptr_t>(&svpp_dpi_invoke_export_task);
  anchor ^= reinterpret_cast<uintptr_t>(&svpp_dpi_get_export_shim);
  detail::RetainOpenArrayAbiSymbols();
  detail::RetainFiberAbiSymbols();
}

}  // namespace svpp::dpi

// =============================================================================
// Standard IEEE 1800-2023 Annex I C ABI (`svdpi.h`)
// =============================================================================

extern "C" {

const char* svDpiVersion(void) { return "1800-2005"; }  // IEEE 1800-2023 Annex I §I.7
svScope svGetScope(void) { return svpp::dpi::g_current_dpi_scope; }

svScope svSetScope(const svScope scope) {
  svScope prev = svpp::dpi::g_current_dpi_scope;
  svpp::dpi::g_current_dpi_scope = scope;
  return prev;
}

const char* svGetNameFromScope(const svScope scope) {
  auto& st = svpp::dpi::State();
  std::scoped_lock lk(st.mu);
  const auto it = st.name_by_scope.find(scope);
  return (it != st.name_by_scope.end()) ? it->second.c_str() : "";
}

svScope svGetScopeFromName(const char* scopeName) {
  if (scopeName == nullptr) {
    return nullptr;
  }
  auto& st = svpp::dpi::State();
  std::scoped_lock lk(st.mu);
  const auto it = st.scope_by_name.find(scopeName);
  return (it != st.scope_by_name.end()) ? it->second : nullptr;
}

int svPutUserData(const svScope scope, void* userKey, void* userData) {
  if (scope == nullptr || userKey == nullptr) {
    return -1;
  }
  auto& st = svpp::dpi::State();
  std::scoped_lock lk(st.mu);
  st.user_data[scope][userKey] = userData;
  return 0;
}

void* svGetUserData(const svScope scope, void* userKey) {
  auto& st = svpp::dpi::State();
  std::scoped_lock lk(st.mu);
  const auto sit = st.user_data.find(scope);
  if (sit == st.user_data.end()) {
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

int svpp_dpi_invoke_export_args(const char* name, int nargs, const int64_t* in_args,
                                int64_t* out_args, int64_t* ret_val) {
  if (name == nullptr || nargs < 0) {
    return -1;
  }
  svpp::dpi::detail::ScopedDpiScopeGuard scope_guard;
  const auto fe = svpp::dpi::FindScopedExport(name);
  if (!fe.has_value() || !fe->invoke) {
    return -1;
  }
  const auto n = static_cast<size_t>(nargs);
  std::vector<svpp::Logic4> sv_args;
  sv_args.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    const uint32_t w =
        (fe->sub != nullptr && i < fe->sub->args.size()) ? fe->sub->args[i].width : 64u;
    const bool sg =
        (fe->sub != nullptr && i < fe->sub->args.size()) ? fe->sub->args[i].is_signed : true;
    const int64_t val = (in_args != nullptr) ? in_args[i] : 0;
    sv_args.push_back(svpp::Logic4::FromI64(w, val, sg));
  }
  auto res = fe->invoke(sv_args);
  if (!res.has_value()) {
    return -1;
  }
  if (out_args != nullptr) {
    for (size_t i = 0; i < n && i < sv_args.size(); ++i) {
      out_args[i] = static_cast<int64_t>(
          sv_args[i].ToTwoState().Resize(64, sv_args[i].IsSigned()).ToU64().value_or(0));
    }
  }
  if (ret_val != nullptr) {
    *ret_val =
        static_cast<int64_t>(res->ToTwoState().Resize(64, res->IsSigned()).ToU64().value_or(0));
  }
  return 0;
}

int svpp_dpi_invoke_export_logic(const char* name, int nargs, svLogicVecVal* const* vec_args,
                                 svLogicVecVal* ret_vec) {
  if (name == nullptr || nargs < 0) {
    return -1;
  }
  svpp::dpi::detail::ScopedDpiScopeGuard scope_guard;
  const auto fe = svpp::dpi::FindScopedExport(name);
  if (!fe.has_value() || !fe->invoke || fe->sub == nullptr) {
    return -1;
  }
  const auto n = static_cast<size_t>(nargs);
  std::vector<svpp::Logic4> sv_args;
  sv_args.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    const uint32_t w = (i < fe->sub->args.size()) ? fe->sub->args[i].width : 32u;
    const bool sg = (i < fe->sub->args.size()) ? fe->sub->args[i].is_signed : false;
    if (i < fe->sub->args.size() && fe->sub->args[i].dir == svpp::ir::ArgDir::kOutput) {
      sv_args.push_back(svpp::Logic4::AllX(w, sg));
    } else {
      const svLogicVecVal* vp = (vec_args != nullptr) ? vec_args[i] : nullptr;
      sv_args.push_back(svpp::dpi::SvLogicVecToLogic4(vp, w, sg));
    }
  }
  auto res = fe->invoke(sv_args);
  if (!res.has_value()) {
    return -1;
  }
  if (vec_args != nullptr) {
    for (size_t i = 0; i < n && i < fe->sub->args.size() && i < sv_args.size(); ++i) {
      if (fe->sub->args[i].dir != svpp::ir::ArgDir::kInput && vec_args[i] != nullptr) {
        const auto out_v = svpp::dpi::Logic4ToSvLogicVec(
            sv_args[i].Resize(fe->sub->args[i].width, fe->sub->args[i].is_signed));
        for (size_t w = 0; w < out_v.size(); ++w) {
          vec_args[i][w] = out_v[w];
        }
      }
    }
  }
  if (ret_vec != nullptr && !fe->sub->returns_void && !fe->sub->is_task) {
    const auto rv =
        svpp::dpi::Logic4ToSvLogicVec(res->Resize(fe->sub->return_width, fe->sub->return_signed));
    for (size_t w = 0; w < rv.size(); ++w) {
      ret_vec[w] = rv[w];
    }
  }
  return 0;
}

int svpp_dpi_invoke_export_task(const char* name, int nargs, const int64_t* in_args,
                                int64_t* out_args) {
  if (name == nullptr || nargs < 0) {
    return -1;
  }
  svpp::dpi::detail::ScopedDpiScopeGuard scope_guard;
  const auto fe = svpp::dpi::FindScopedExport(name);
  if (fe.has_value() && fe->sub != nullptr && fe->sub->is_task) {
    const auto n = static_cast<size_t>(nargs);
    std::vector<svpp::sim::DpiArgVal> sv_args;
    sv_args.reserve(n);
    for (size_t i = 0; i < n; ++i) {
      const uint32_t w = (i < fe->sub->args.size()) ? fe->sub->args[i].width : 64u;
      const bool sg = (i < fe->sub->args.size()) ? fe->sub->args[i].is_signed : true;
      const int64_t val = (in_args != nullptr) ? in_args[i] : 0;
      svpp::sim::DpiArgVal dv;
      dv.bits = svpp::Logic4::FromI64(w, val, sg);
      sv_args.push_back(std::move(dv));
    }
    svpp::sim::DpiArgVal ret;
    bool failed = false;
    if (svpp::dpi::detail::TryYieldActiveFiberForExport(fe->subprogram_id, sv_args, ret, failed)) {
      if (failed) {
        return -1;
      }
      if (out_args != nullptr) {
        for (size_t i = 0; i < n && i < sv_args.size(); ++i) {
          out_args[i] = static_cast<int64_t>(sv_args[i]
                                                 .bits.ToTwoState()
                                                 .Resize(64, sv_args[i].bits.IsSigned())
                                                 .ToU64()
                                                 .value_or(0));
        }
      }
      return 0;
    }
  }
  return svpp_dpi_invoke_export_args(name, nargs, in_args, out_args, nullptr);
}

}  // extern "C"
