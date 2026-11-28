#include "svl/vpi/vpi.hpp"

#include <dlfcn.h>
#include <fmt/format.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <unordered_map>

namespace svl::vpi {

namespace {

enum class HandleKind : uint8_t {
  kScope,
  kSignal,
  kArray,
  kArrayWord,
  kConstInt,
  kIterator,
  kCallback,
};

struct HandleObj {
  HandleKind kind = HandleKind::kScope;
  uint32_t index = 0;
  uint32_t sub_index = 0;
  int32_t const_int = 0;
  std::vector<vpiHandle> iter_items;
  size_t iter_pos = 0;
  bool cb_active = true;
};

struct RegisteredCb {
  vpiHandle handle = nullptr;
  PLI_INT32 reason = 0;
  PLI_INT32 (*rtn)(p_cb_data) = nullptr;
  vpiHandle obj = nullptr;
  PLI_BYTE8* user_data = nullptr;
  PLI_INT32 value_format = vpiBinStrVal;
  bool active = true;
};

uint64_t ReadVpiTime(const p_vpi_time tp) noexcept {
  if (tp == nullptr) {
    return 0u;
  }
  return (static_cast<uint64_t>(tp->high) << 32u) | static_cast<uint64_t>(tp->low);
}

void FillVpiValue(const Logic4& lv, p_vpi_value value_p, std::deque<std::string>& str_pool,
                  std::deque<std::vector<s_vpi_vecval_vpi>>& vec_pool) {
  auto intern = [&](std::string s) -> char* {
    str_pool.push_back(std::move(s));
    return str_pool.back().data();
  };

  if (value_p->format == vpiObjTypeVal) {
    value_p->format = (lv.Width() == 1u) ? vpiScalarVal : vpiBinStrVal;
  }

  switch (value_p->format) {
    case vpiIntVal:
      value_p->value.integer =
          static_cast<PLI_INT32>(lv.Resize(32, lv.IsSigned()).ToU64().value_or(0));
      break;
    case vpiScalarVal: {
      const Bit4 b = lv.Bit(0);
      if (b == Bit4::kZero) {
        value_p->value.scalar = vpi0;
      } else if (b == Bit4::kOne) {
        value_p->value.scalar = vpi1;
      } else if (b == Bit4::kZ) {
        value_p->value.scalar = vpiZ;
      } else {
        value_p->value.scalar = vpiX;
      }
      break;
    }
    case vpiBinStrVal: {
      std::string bits;
      bits.reserve(lv.Width());
      for (uint32_t i = lv.Width(); i-- > 0;) {
        bits.push_back(Bit4ToChar(lv.Bit(i)));
      }
      value_p->value.str = intern(std::move(bits));
      break;
    }
    case vpiHexStrVal: {
      const std::string sv = lv.FormatCompactSv();
      const size_t pos = sv.find("'h");
      value_p->value.str = intern(pos != std::string::npos ? sv.substr(pos + 2) : sv);
      break;
    }
    case vpiDecStrVal: {
      if (lv.IsKnown()) {
        value_p->value.str = intern(fmt::format("{}", lv.ToU64().value_or(0)));
      } else {
        value_p->value.str = intern("x");
      }
      break;
    }
    case vpiVectorVal: {
      const auto vw = lv.ValWords();
      const auto xz = lv.XzWords();
      std::vector<s_vpi_vecval_vpi> vec(vw.size());
      for (size_t i = 0; i < vw.size(); ++i) {
        vec[i].aval = vw[i] ^ xz[i];
        vec[i].bval = xz[i];
      }
      vec_pool.push_back(std::move(vec));
      value_p->value.vector = vec_pool.back().data();
      break;
    }
    case vpiRealVal:
      value_p->value.real = static_cast<double>(lv.ToU64().value_or(0));
      break;
    case vpiStringVal: {
      std::string out;
      const uint32_t nbytes = (lv.Width() + 7u) / 8u;
      for (uint32_t b = nbytes; b-- > 0;) {
        uint8_t ch = 0;
        for (uint32_t k = 0; k < 8u; ++k) {
          const uint32_t bit = b * 8u + k;
          if (bit < lv.Width() && lv.Bit(bit) == Bit4::kOne) {
            ch |= static_cast<uint8_t>(1u << k);
          }
        }
        if (ch != 0) {
          out.push_back(static_cast<char>(ch));
        }
      }
      value_p->value.str = intern(std::move(out));
      break;
    }
    default:
      break;
  }
}

Logic4 DecodeVpiValue(const p_vpi_value value_p, uint32_t width, bool is_signed) {
  if (value_p == nullptr) {
    return Logic4::Zero(width, is_signed);
  }
  switch (value_p->format) {
    case vpiIntVal:
      return Logic4::FromI64(width, value_p->value.integer, is_signed);
    case vpiScalarVal: {
      Bit4 b = Bit4::kZero;
      if (value_p->value.scalar == vpi1 || value_p->value.scalar == vpiH) {
        b = Bit4::kOne;
      } else if (value_p->value.scalar == vpiZ) {
        b = Bit4::kZ;
      } else if (value_p->value.scalar == vpiX || value_p->value.scalar == vpiDontCare) {
        b = Bit4::kX;
      }
      Logic4 lv = Logic4::Zero(width, is_signed);
      lv.SetBit(0, b);
      return lv;
    }
    case vpiBinStrVal: {
      if (value_p->value.str != nullptr) {
        const std::string lit = fmt::format("{}'b{}", width, value_p->value.str);
        if (auto parsed = Logic4::ParseSvLiteral(lit); parsed.has_value()) {
          return parsed->Resize(width, is_signed);
        }
      }
      return Logic4::Zero(width, is_signed);
    }
    case vpiHexStrVal: {
      if (value_p->value.str != nullptr) {
        const std::string lit = fmt::format("{}'h{}", width, value_p->value.str);
        if (auto parsed = Logic4::ParseSvLiteral(lit); parsed.has_value()) {
          return parsed->Resize(width, is_signed);
        }
      }
      return Logic4::Zero(width, is_signed);
    }
    case vpiVectorVal: {
      if (value_p->value.vector != nullptr) {
        const size_t nwords = (width + 31u) / 32u;
        std::vector<uint32_t> val(nwords, 0u);
        std::vector<uint32_t> xz(nwords, 0u);
        for (size_t i = 0; i < nwords; ++i) {
          xz[i] = value_p->value.vector[i].bval;
          val[i] = value_p->value.vector[i].aval ^ value_p->value.vector[i].bval;
        }
        return Logic4::FromPlanes(width, is_signed, std::move(val), std::move(xz));
      }
      return Logic4::Zero(width, is_signed);
    }
    case vpiStringVal: {
      Logic4 lv = Logic4::Zero(width, is_signed);
      if (value_p->value.str != nullptr) {
        const size_t len = std::strlen(value_p->value.str);
        for (size_t i = 0; i < len; ++i) {
          const auto ch = static_cast<uint8_t>(value_p->value.str[len - 1u - i]);
          for (uint32_t k = 0; k < 8u; ++k) {
            const auto bit = static_cast<uint32_t>(i * 8u + k);
            if (bit < width) {
              const auto shifted = static_cast<uint32_t>(ch) >> k;
              lv.SetBit(bit, (shifted & 1u) != 0u ? Bit4::kOne : Bit4::kZero);
            }
          }
        }
      }
      return lv;
    }
    default:
      return Logic4::Zero(width, is_signed);
  }
}

}  // namespace

struct VpiSession::Impl final : public sim::PhaseHook {
  const ir::SimDesign& design;
  sim::Kernel& kernel;
  std::vector<std::unique_ptr<HandleObj>> handles;
  std::unordered_map<uint32_t, vpiHandle> scope_handles;
  std::unordered_map<uint32_t, vpiHandle> signal_handles;
  std::unordered_map<uint32_t, vpiHandle> array_handles;
  std::vector<RegisteredCb> callbacks;
  std::vector<void*> loaded_libs;
  std::deque<std::string> str_pool;
  std::deque<std::vector<s_vpi_vecval_vpi>> vec_pool;
  std::string vpi_log;
  bool keep_libs_open = false;

  Impl(const ir::SimDesign& d, sim::Kernel& k) : design(d), kernel(k) {
    for (const ir::SimScope& sc : design.scopes) {
      auto h = std::make_unique<HandleObj>();
      h->kind = HandleKind::kScope;
      h->index = static_cast<uint32_t>(sc.id.Index());
      scope_handles[h->index] = h.get();
      handles.push_back(std::move(h));
    }
    for (const ir::SimSignal& sig : design.signals) {
      auto h = std::make_unique<HandleObj>();
      h->kind = HandleKind::kSignal;
      h->index = static_cast<uint32_t>(sig.id.Index());
      signal_handles[h->index] = h.get();
      handles.push_back(std::move(h));
    }
    for (const ir::SimArray& arr : design.arrays) {
      auto h = std::make_unique<HandleObj>();
      h->kind = HandleKind::kArray;
      h->index = static_cast<uint32_t>(arr.id.Index());
      array_handles[h->index] = h.get();
      handles.push_back(std::move(h));
    }
  }

  ~Impl() override {
    if (!keep_libs_open) {
      for (void* lib : loaded_libs) {
        if (lib != nullptr) {
          ::dlclose(lib);
        }
      }
    }
  }

  char* InternStr(std::string s) {
    str_pool.push_back(std::move(s));
    return str_pool.back().data();
  }

  vpiHandle MakeConstIntHandle(int32_t val) {
    auto h = std::make_unique<HandleObj>();
    h->kind = HandleKind::kConstInt;
    h->const_int = val;
    vpiHandle raw = h.get();
    handles.push_back(std::move(h));
    return raw;
  }

  void FireOneCallback(size_t idx, const Logic4* val_override = nullptr) {
    if (idx >= callbacks.size() || !callbacks[idx].active || callbacks[idx].rtn == nullptr) {
      return;
    }
    const PLI_INT32 reason = callbacks[idx].reason;
    auto* rtn = callbacks[idx].rtn;
    vpiHandle obj = callbacks[idx].obj;
    PLI_BYTE8* udata = callbacks[idx].user_data;
    const PLI_INT32 fmt_req = callbacks[idx].value_format;

    // One-shot timed / synch callbacks auto-deactivate before invoking `cb_rtn` per IEEE 1800 §38.
    if (reason == cbAfterDelay || reason == cbReadWriteSynch || reason == cbReadOnlySynch ||
        reason == cbNextSimTime || reason == cbStartOfSimulation || reason == cbEndOfSimulation) {
      callbacks[idx].active = false;
    }

    s_vpi_time tm{};
    tm.type = vpiSimTime;
    const uint64_t now = kernel.CurrentTime();
    tm.high = static_cast<PLI_UINT32>(now >> 32u);
    tm.low = static_cast<PLI_UINT32>(now & 0xFFFF'FFFFu);
    tm.real = static_cast<double>(now);

    s_vpi_value val{};
    val.format = fmt_req;
    if (val_override != nullptr && fmt_req != vpiSuppressVal) {
      FillVpiValue(*val_override, &val, str_pool, vec_pool);
    }

    s_cb_data cb{};
    cb.reason = reason;
    cb.cb_rtn = rtn;
    cb.obj = obj;
    cb.time = &tm;
    cb.value = (val_override != nullptr && fmt_req != vpiSuppressVal) ? &val : nullptr;
    cb.user_data = udata;
    (void)rtn(&cb);
  }

  void FireReason(PLI_INT32 reason) {
    const size_t n = callbacks.size();
    for (size_t i = 0; i < n; ++i) {
      if (callbacks[i].active && callbacks[i].reason == reason && callbacks[i].rtn != nullptr) {
        FireOneCallback(i);
      }
    }
  }

  void OnValueChange(uint64_t time, uint32_t delta, SignalId sig, const Logic4& value,
                     ProcessId driver) override {
    (void)time;
    (void)delta;
    (void)driver;
    const auto hit = signal_handles.find(static_cast<uint32_t>(sig.Index()));
    if (hit == signal_handles.end()) {
      return;
    }
    vpiHandle target = hit->second;
    const size_t n = callbacks.size();
    for (size_t i = 0; i < n; ++i) {
      if (callbacks[i].active && callbacks[i].reason == cbValueChange &&
          callbacks[i].obj == target && callbacks[i].rtn != nullptr) {
        FireOneCallback(i, &value);
      }
    }
  }
};

namespace {

thread_local VpiSession::Impl* g_active_vpi = nullptr;

}  // namespace

VpiSession::VpiSession(const ir::SimDesign& design, sim::Kernel& kernel)
    : impl_(std::make_unique<Impl>(design, kernel)) {
  RetainVpiAbiSymbols();
  g_active_vpi = impl_.get();
  kernel.SetPhaseHook(impl_.get());
}

VpiSession::~VpiSession() {
  impl_->kernel.SetPhaseHook(nullptr);
  if (g_active_vpi == impl_.get()) {
    g_active_vpi = nullptr;
  }
}

Status VpiSession::LoadPlugin(const std::filesystem::path& plugin_path, bool global_symbols) {
  RetainVpiAbiSymbols();
  const int flags = RTLD_NOW | (global_symbols ? RTLD_GLOBAL : RTLD_LOCAL);
  void* lib = ::dlopen(plugin_path.c_str(), flags);
  if (lib == nullptr) {
    const char* err = ::dlerror();
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to dlopen VPI plugin '{}': {}",
                                                plugin_path.string(), err != nullptr ? err : "")));
  }
  impl_->loaded_libs.push_back(lib);

  using StartupFn = void (*)();
  void* sym = ::dlsym(lib, "vlog_startup_routines");
  if (sym == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime, "VPI plugin missing 'vlog_startup_routines' table"));
  }
  auto* table = reinterpret_cast<StartupFn*>(sym);
  for (size_t i = 0; table[i] != nullptr; ++i) {
    table[i]();
  }
  return OkStatus();
}

Status VpiSession::LoadCocotb(const CocotbEnv& env, std::string_view test_module,
                              const std::optional<std::filesystem::path>& pythonpath) {
  // Export cocotb 2.1.0 GPI/PyGPI runtime environment variables before loading `libcocotbvpi`.
  const std::string mod_str(test_module);
  (void)::setenv("COCOTB_TEST_MODULES", mod_str.c_str(), 1);
  (void)::setenv("MODULE", mod_str.c_str(), 1);
  (void)::setenv("LIBPYTHON_LOC", env.libpython.c_str(), 1);
  (void)::setenv("PYGPI_PYTHON_BIN", env.python_bin.c_str(), 1);
  (void)::setenv("PYGPI_ENTRY_POINT", env.pygpi_entry.c_str(), 1);
  const std::string gpi_users =
      !env.libpython.empty() ? (env.libpython.string() + ";" + env.pygpi_entry) : env.pygpi_entry;
  (void)::setenv("GPI_USERS", gpi_users.c_str(), 1);

  if (pythonpath.has_value()) {
    std::string pp = pythonpath->string();
    if (const char* cur = std::getenv("PYTHONPATH"); cur != nullptr && cur[0] != '\0') {
      pp += ':';
      pp += cur;
    }
    (void)::setenv("PYTHONPATH", pp.c_str(), 1);
  }

  // Keep CPython / libgpi resident for process lifetime (CPython cannot safely dlclose/reinit).
  impl_->keep_libs_open = true;
  if (!env.libpython.empty() && std::filesystem::exists(env.libpython)) {
    (void)::dlopen(env.libpython.c_str(), RTLD_NOW | RTLD_GLOBAL);
  }
  return LoadPlugin(env.vpi_lib, /*global_symbols=*/true);
}

Result<sim::RunResult> VpiSession::Run() {
  g_active_vpi = impl_.get();
  impl_->FireReason(cbStartOfSimulation);
  SVL_ASSIGN_OR_RETURN(sim::RunResult res, impl_->kernel.Run());
  impl_->FireReason(cbEndOfSimulation);
  return res;
}

const std::string& VpiSession::VpiLog() const noexcept {
  return impl_->vpi_log;
}

Result<CocotbEnv> DiscoverCocotbEnv(std::optional<std::filesystem::path> python_override) {
  std::vector<std::filesystem::path> candidates;
  if (python_override.has_value()) {
    candidates.push_back(*python_override);
  } else {
    if (const char* env_py = std::getenv("PYGPI_PYTHON_BIN"); env_py != nullptr && env_py[0] != 0) {
      candidates.emplace_back(env_py);
    }
    candidates.emplace_back("/opt/miniconda3/bin/python3");
    candidates.emplace_back("python3");
  }

  constexpr const char* kProbe =
      "import cocotb_tools.config as c, find_libpython; "
      "print('VPI=' + str(c.lib_name_path('vpi', 'icarus'))); "
      "print('LIBS=' + str(c.libs_dir)); "
      "print('LIBPYTHON=' + str(find_libpython.find_libpython() or '')); "
      "print('PYGPI=' + str(c.pygpi_entry_point()))";

  for (const auto& py : candidates) {
    std::array<int, 2> fds{-1, -1};
    if (::pipe(fds.data()) != 0) {
      continue;
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
      ::close(fds[0]);
      ::close(fds[1]);
      continue;
    }
    if (pid == 0) {
      ::close(fds[0]);
      (void)::dup2(fds[1], STDOUT_FILENO);
      ::close(fds[1]);
      std::string py_str = py.string();
      std::string flag_c = "-c";
      std::string probe_str(kProbe);
      std::array<char*, 4> argv{py_str.data(), flag_c.data(), probe_str.data(), nullptr};
      ::execvp(py_str.c_str(), argv.data());
      ::_exit(127);
    }
    ::close(fds[1]);
    std::string out;
    std::array<char, 512> buf{};
    while (true) {
      const ssize_t n = ::read(fds[0], buf.data(), buf.size());
      if (n <= 0) {
        break;
      }
      out.append(buf.data(), static_cast<size_t>(n));
    }
    ::close(fds[0]);
    int status = 0;
    (void)::waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
      continue;
    }

    CocotbEnv env;
    env.python_bin = py;
    size_t pos = 0;
    while (pos < out.size()) {
      size_t nl = out.find('\n', pos);
      if (nl == std::string::npos) {
        nl = out.size();
      }
      const std::string_view line(out.data() + pos, nl - pos);
      pos = nl + 1u;
      if (line.starts_with("VPI=")) {
        env.vpi_lib = std::string(line.substr(4));
      } else if (line.starts_with("LIBS=")) {
        env.libs_dir = std::string(line.substr(5));
      } else if (line.starts_with("LIBPYTHON=")) {
        env.libpython = std::string(line.substr(10));
      } else if (line.starts_with("PYGPI=")) {
        env.pygpi_entry = std::string(line.substr(6));
      }
    }
    if (!env.vpi_lib.empty() && std::filesystem::exists(env.vpi_lib) && !env.libpython.empty()) {
      return env;
    }
  }
  return std::unexpected(
      Error::Make(ErrorCode::kIo, "cocotb 2.1.0 Python environment not found on host"));
}

void RetainVpiAbiSymbols() noexcept {
  static volatile uintptr_t anchor = 0;
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_handle);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_handle_by_index);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_handle_by_name);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_iterate);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_scan);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_get);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_get_str);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_get_value);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_put_value);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_get_time);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_register_cb);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_remove_cb);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_control);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_free_object);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_release_handle);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_get_vlog_info);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_chk_error);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_printf);
}

}  // namespace svl::vpi

// =============================================================================
// Standard IEEE 1800-2023 Annex K C ABI (`vpi_user.h`)
// =============================================================================

extern "C" {

vpiHandle vpi_handle(PLI_INT32 type, vpiHandle refHandle) {
  auto* ctx = svl::vpi::g_active_vpi;
  if (ctx == nullptr || refHandle == nullptr) {
    return nullptr;
  }
  const auto* obj = static_cast<const svl::vpi::HandleObj*>(refHandle);
  if (obj->kind == svl::vpi::HandleKind::kSignal && obj->index < ctx->design.signals.size()) {
    const svl::ir::SimSignal& sig = ctx->design.signals[obj->index];
    if (type == vpiLeftRange) {
      return ctx->MakeConstIntHandle(sig.msb);
    }
    if (type == vpiRightRange) {
      return ctx->MakeConstIntHandle(sig.lsb);
    }
    if (type == vpiScope && sig.scope.IsValid()) {
      return ctx->scope_handles[static_cast<uint32_t>(sig.scope.Index())];
    }
  } else if (obj->kind == svl::vpi::HandleKind::kArray && obj->index < ctx->design.arrays.size()) {
    const svl::ir::SimArray& arr = ctx->design.arrays[obj->index];
    if (!arr.dims.empty()) {
      if (type == vpiLeftRange) {
        return ctx->MakeConstIntHandle(arr.dims[0].left);
      }
      if (type == vpiRightRange) {
        return ctx->MakeConstIntHandle(arr.dims[0].right);
      }
    }
    if (type == vpiScope && arr.scope.IsValid()) {
      return ctx->scope_handles[static_cast<uint32_t>(arr.scope.Index())];
    }
  } else if (obj->kind == svl::vpi::HandleKind::kScope && obj->index < ctx->design.scopes.size()) {
    const svl::ir::SimScope& sc = ctx->design.scopes[obj->index];
    if ((type == vpiScope || type == vpiModule) && sc.parent.IsValid()) {
      return ctx->scope_handles[static_cast<uint32_t>(sc.parent.Index())];
    }
  }
  return nullptr;
}

vpiHandle vpi_handle_by_index(vpiHandle object, PLI_INT32 indx) {
  auto* ctx = svl::vpi::g_active_vpi;
  if (ctx == nullptr || object == nullptr) {
    return nullptr;
  }
  const auto* obj = static_cast<const svl::vpi::HandleObj*>(object);
  if (obj->kind == svl::vpi::HandleKind::kArray && obj->index < ctx->design.arrays.size()) {
    const svl::ir::SimArray& arr = ctx->design.arrays[obj->index];
    const auto norm = arr.NormalizeIndex(0, indx);
    if (!norm.has_value()) {
      return nullptr;
    }
    auto h = std::make_unique<svl::vpi::HandleObj>();
    h->kind = svl::vpi::HandleKind::kArrayWord;
    h->index = obj->index;
    h->sub_index = *norm;
    vpiHandle raw = h.get();
    ctx->handles.push_back(std::move(h));
    return raw;
  }
  return nullptr;
}

vpiHandle vpi_handle_by_name(const PLI_BYTE8* name, vpiHandle scope) {
  auto* ctx = svl::vpi::g_active_vpi;
  if (ctx == nullptr || name == nullptr) {
    return nullptr;
  }
  std::string full_name(name);
  if (scope != nullptr) {
    const auto* sc_obj = static_cast<const svl::vpi::HandleObj*>(scope);
    if (sc_obj->kind == svl::vpi::HandleKind::kScope && sc_obj->index < ctx->design.scopes.size()) {
      full_name = ctx->design.scopes[sc_obj->index].full_path + "." + full_name;
    }
  }
  if (const auto sid = ctx->design.FindSignal(full_name); sid.has_value()) {
    return ctx->signal_handles[static_cast<uint32_t>(sid->Index())];
  }
  if (const auto ait = ctx->design.array_by_path.find(full_name);
      ait != ctx->design.array_by_path.end()) {
    return ctx->array_handles[static_cast<uint32_t>(ait->second.Index())];
  }
  if (const auto scit = ctx->design.scope_by_path.find(full_name);
      scit != ctx->design.scope_by_path.end()) {
    return ctx->scope_handles[static_cast<uint32_t>(scit->second.Index())];
  }
  return nullptr;
}

vpiHandle vpi_iterate(PLI_INT32 type, vpiHandle refHandle) {
  auto* ctx = svl::vpi::g_active_vpi;
  if (ctx == nullptr) {
    return nullptr;
  }
  auto iter = std::make_unique<svl::vpi::HandleObj>();
  iter->kind = svl::vpi::HandleKind::kIterator;
  if ((type == vpiModule || type == vpiInstance) && refHandle == nullptr) {
    for (const svl::ir::SimScope& sc : ctx->design.scopes) {
      if (!sc.parent.IsValid()) {
        iter->iter_items.push_back(ctx->scope_handles[static_cast<uint32_t>(sc.id.Index())]);
      }
    }
  } else if (refHandle != nullptr) {
    const auto* ref = static_cast<const svl::vpi::HandleObj*>(refHandle);
    if (ref->kind == svl::vpi::HandleKind::kScope && ref->index < ctx->design.scopes.size()) {
      const svl::ir::SimScope& sc = ctx->design.scopes[ref->index];
      if (type == vpiModule || type == vpiInternalScope || type == vpiInstance) {
        for (svl::ScopeId cid : sc.children) {
          iter->iter_items.push_back(ctx->scope_handles[static_cast<uint32_t>(cid.Index())]);
        }
      } else if (type == vpiNet) {
        for (svl::SignalId sid : sc.signals) {
          if (ctx->design.signals[sid.Index()].net_kind != svl::NetKind::kVar) {
            iter->iter_items.push_back(ctx->signal_handles[static_cast<uint32_t>(sid.Index())]);
          }
        }
      } else if (type == vpiReg || type == vpiVariables) {
        for (svl::SignalId sid : sc.signals) {
          if (ctx->design.signals[sid.Index()].net_kind == svl::NetKind::kVar) {
            iter->iter_items.push_back(ctx->signal_handles[static_cast<uint32_t>(sid.Index())]);
          }
        }
      } else if (type == vpiPort) {
        for (svl::SignalId sid : sc.signals) {
          if (ctx->design.signals[sid.Index()].is_port) {
            iter->iter_items.push_back(ctx->signal_handles[static_cast<uint32_t>(sid.Index())]);
          }
        }
      } else if (type == vpiRegArray || type == vpiNetArray || type == vpiMemory) {
        for (svl::ArrayId aid : sc.arrays) {
          iter->iter_items.push_back(ctx->array_handles[static_cast<uint32_t>(aid.Index())]);
        }
      }
    }
  }
  if (iter->iter_items.empty()) {
    return nullptr;
  }
  vpiHandle raw = iter.get();
  ctx->handles.push_back(std::move(iter));
  return raw;
}

vpiHandle vpi_scan(vpiHandle iterator) {
  if (iterator == nullptr) {
    return nullptr;
  }
  auto* obj = static_cast<svl::vpi::HandleObj*>(iterator);
  if (obj->kind != svl::vpi::HandleKind::kIterator || obj->iter_pos >= obj->iter_items.size()) {
    return nullptr;
  }
  return obj->iter_items[obj->iter_pos++];
}

PLI_INT32 vpi_get(PLI_INT32 property, vpiHandle object) {
  auto* ctx = svl::vpi::g_active_vpi;
  if (ctx == nullptr) {
    return 0;
  }
  if (property == vpiTimePrecision) {
    return ctx->design.timescale.precision_exp;
  }
  if (property == vpiTimeUnit) {
    return ctx->design.timescale.unit_exp;
  }
  if (object == nullptr) {
    return 0;
  }
  const auto* obj = static_cast<const svl::vpi::HandleObj*>(object);
  if (obj->kind == svl::vpi::HandleKind::kConstInt) {
    if (property == vpiType) {
      return vpiConstant;
    }
    if (property == vpiConstType) {
      return vpiDecConst;
    }
    if (property == vpiSize) {
      return 32;
    }
    return 0;
  }
  if (obj->kind == svl::vpi::HandleKind::kScope && obj->index < ctx->design.scopes.size()) {
    if (property == vpiType) {
      return vpiModule;
    }
    if (property == vpiTopModule) {
      return ctx->design.scopes[obj->index].parent.IsValid() ? 0 : 1;
    }
    return 0;
  }
  if (obj->kind == svl::vpi::HandleKind::kSignal && obj->index < ctx->design.signals.size()) {
    const svl::ir::SimSignal& sig = ctx->design.signals[obj->index];
    switch (property) {
      case vpiType:
        return (sig.net_kind == svl::NetKind::kVar) ? vpiReg : vpiNet;
      case vpiSize:
        return static_cast<PLI_INT32>(sig.width);
      case vpiSigned:
        return sig.is_signed ? 1 : 0;
      case vpiScalar:
        return sig.width == 1u ? 1 : 0;
      case vpiVector:
        return sig.width > 1u ? 1 : 0;
      case vpiDirection:
        return sig.is_inout ? vpiInout : vpiNoDirection;
      case vpiArray:
        return 0;
      default:
        return 0;
    }
  }
  if (obj->kind == svl::vpi::HandleKind::kArray && obj->index < ctx->design.arrays.size()) {
    const svl::ir::SimArray& arr = ctx->design.arrays[obj->index];
    if (property == vpiType) {
      return vpiRegArray;
    }
    if (property == vpiSize) {
      return static_cast<PLI_INT32>(arr.total_elems);
    }
    if (property == vpiArray) {
      return 1;
    }
    return 0;
  }
  if (obj->kind == svl::vpi::HandleKind::kArrayWord && obj->index < ctx->design.arrays.size()) {
    const svl::ir::SimArray& arr = ctx->design.arrays[obj->index];
    if (property == vpiType) {
      return vpiMemoryWord;
    }
    if (property == vpiSize) {
      return static_cast<PLI_INT32>(arr.elem_width);
    }
    if (property == vpiSigned) {
      return arr.elem_signed ? 1 : 0;
    }
    return 0;
  }
  return 0;
}

PLI_BYTE8* vpi_get_str(PLI_INT32 property, vpiHandle object) {
  auto* ctx = svl::vpi::g_active_vpi;
  if (ctx == nullptr || object == nullptr) {
    return nullptr;
  }
  const auto* obj = static_cast<const svl::vpi::HandleObj*>(object);
  if (obj->kind == svl::vpi::HandleKind::kScope && obj->index < ctx->design.scopes.size()) {
    const svl::ir::SimScope& sc = ctx->design.scopes[obj->index];
    if (property == vpiName) {
      return ctx->InternStr(sc.name);
    }
    if (property == vpiFullName) {
      return ctx->InternStr(sc.full_path);
    }
    if (property == vpiDefName) {
      return ctx->InternStr(sc.module_name);
    }
    if (property == vpiType) {
      return ctx->InternStr("vpiModule");
    }
  } else if (obj->kind == svl::vpi::HandleKind::kSignal &&
             obj->index < ctx->design.signals.size()) {
    const svl::ir::SimSignal& sig = ctx->design.signals[obj->index];
    if (property == vpiName) {
      return ctx->InternStr(sig.name);
    }
    if (property == vpiFullName) {
      return ctx->InternStr(sig.full_path);
    }
    if (property == vpiType) {
      return ctx->InternStr((sig.net_kind == svl::NetKind::kVar) ? "vpiReg" : "vpiNet");
    }
  } else if (obj->kind == svl::vpi::HandleKind::kArray && obj->index < ctx->design.arrays.size()) {
    const svl::ir::SimArray& arr = ctx->design.arrays[obj->index];
    if (property == vpiName) {
      return ctx->InternStr(arr.name);
    }
    if (property == vpiFullName) {
      return ctx->InternStr(arr.full_path);
    }
    if (property == vpiType) {
      return ctx->InternStr("vpiRegArray");
    }
  }
  return ctx->InternStr("");
}

void vpi_get_value(vpiHandle expr, p_vpi_value value_p) {
  auto* ctx = svl::vpi::g_active_vpi;
  if (ctx == nullptr || expr == nullptr || value_p == nullptr) {
    return;
  }
  const auto* obj = static_cast<const svl::vpi::HandleObj*>(expr);
  if (obj->kind == svl::vpi::HandleKind::kConstInt) {
    const svl::Logic4 lv = svl::Logic4::FromI64(32, obj->const_int, true);
    svl::vpi::FillVpiValue(lv, value_p, ctx->str_pool, ctx->vec_pool);
    return;
  }
  if (obj->kind == svl::vpi::HandleKind::kArrayWord && obj->index < ctx->design.arrays.size()) {
    const svl::ArrayId aid(obj->index);
    const svl::Logic4 lv =
        ctx->kernel.State().ReadArrayElem(aid, obj->sub_index).value_or(svl::Logic4::AllX(1));
    svl::vpi::FillVpiValue(lv, value_p, ctx->str_pool, ctx->vec_pool);
    return;
  }
  if (obj->kind != svl::vpi::HandleKind::kSignal || obj->index >= ctx->design.signals.size()) {
    return;
  }
  const svl::SignalId sid(obj->index);
  const svl::Logic4 lv = ctx->kernel.State().ReadEffective(sid).value_or(svl::Logic4::AllX(1));
  svl::vpi::FillVpiValue(lv, value_p, ctx->str_pool, ctx->vec_pool);
}

vpiHandle vpi_put_value(vpiHandle object, p_vpi_value value_p, p_vpi_time time_p, PLI_INT32 flags) {
  auto* ctx = svl::vpi::g_active_vpi;
  if (ctx == nullptr || object == nullptr) {
    return nullptr;
  }
  const auto* obj = static_cast<const svl::vpi::HandleObj*>(object);
  if (obj->kind == svl::vpi::HandleKind::kArrayWord && obj->index < ctx->design.arrays.size()) {
    const svl::ir::SimArray& arr = ctx->design.arrays[obj->index];
    const svl::Logic4 lv = svl::vpi::DecodeVpiValue(value_p, arr.elem_width, arr.elem_signed);
    if (const auto wr =
            ctx->kernel.MutableState().WriteArrayElem(svl::ArrayId(obj->index), obj->sub_index, lv);
        !wr.has_value()) {
      return nullptr;
    }
    return object;
  }
  if (obj->kind != svl::vpi::HandleKind::kSignal || obj->index >= ctx->design.signals.size()) {
    return nullptr;
  }
  const svl::SignalId sid(obj->index);
  const svl::ir::SimSignal& meta = ctx->design.signals[obj->index];
  const auto base_flag = static_cast<PLI_INT32>(static_cast<uint32_t>(flags) & 0x0FFFu);

  if (base_flag == vpiReleaseFlag) {
    if (const auto r = ctx->kernel.ExternalRelease(sid); !r.has_value()) {
      return nullptr;
    }
    return object;
  }
  if (value_p == nullptr) {
    return nullptr;
  }

  const svl::Logic4 lv = svl::vpi::DecodeVpiValue(value_p, meta.width, meta.is_signed);
  const uint64_t delay = (base_flag == vpiInertialDelay || base_flag == vpiTransportDelay ||
                          base_flag == vpiPureTransportDelay)
                             ? svl::vpi::ReadVpiTime(time_p)
                             : 0u;

  if (delay > 0u) {
    ctx->kernel.ScheduleAfterDelay(delay, [ctx, sid, lv]() {
      const auto dep = ctx->kernel.ExternalDeposit(sid, lv);
      (void)dep;
    });
    return object;
  }

  if (base_flag == vpiForceFlag) {
    if (const auto f = ctx->kernel.ExternalForce(sid, lv); !f.has_value()) {
      return nullptr;
    }
  } else {
    if (const auto d = ctx->kernel.ExternalDeposit(sid, lv); !d.has_value()) {
      return nullptr;
    }
  }
  return object;
}

void vpi_get_time(vpiHandle object, p_vpi_time time_p) {
  (void)object;
  auto* ctx = svl::vpi::g_active_vpi;
  if (ctx == nullptr || time_p == nullptr) {
    return;
  }
  const uint64_t now = ctx->kernel.CurrentTime();
  time_p->high = static_cast<PLI_UINT32>(now >> 32u);
  time_p->low = static_cast<PLI_UINT32>(now & 0xFFFF'FFFFu);
  time_p->real = static_cast<double>(now);
}

vpiHandle vpi_register_cb(p_cb_data cb_data_p) {
  auto* ctx = svl::vpi::g_active_vpi;
  if (ctx == nullptr || cb_data_p == nullptr) {
    return nullptr;
  }
  const size_t cb_idx = ctx->callbacks.size();
  auto h = std::make_unique<svl::vpi::HandleObj>();
  h->kind = svl::vpi::HandleKind::kCallback;
  h->index = static_cast<uint32_t>(cb_idx);
  vpiHandle raw = h.get();
  ctx->handles.push_back(std::move(h));

  const PLI_INT32 val_fmt = (cb_data_p->value != nullptr) ? cb_data_p->value->format : vpiBinStrVal;
  ctx->callbacks.push_back(svl::vpi::RegisteredCb{
      .handle = raw,
      .reason = cb_data_p->reason,
      .rtn = cb_data_p->cb_rtn,
      .obj = cb_data_p->obj,
      .user_data = cb_data_p->user_data,
      .value_format = val_fmt,
      .active = true,
  });

  if (cb_data_p->reason == cbAfterDelay) {
    const uint64_t delay = svl::vpi::ReadVpiTime(cb_data_p->time);
    ctx->kernel.ScheduleAfterDelay(delay, [ctx, cb_idx]() { ctx->FireOneCallback(cb_idx); });
  } else if (cb_data_p->reason == cbReadWriteSynch) {
    const uint64_t delay = svl::vpi::ReadVpiTime(cb_data_p->time);
    if (delay == 0u) {
      ctx->kernel.ScheduleReadWriteSynch([ctx, cb_idx]() { ctx->FireOneCallback(cb_idx); });
    } else {
      ctx->kernel.ScheduleAfterDelay(delay, [ctx, cb_idx]() {
        ctx->kernel.ScheduleReadWriteSynch([ctx, cb_idx]() { ctx->FireOneCallback(cb_idx); });
      });
    }
  } else if (cb_data_p->reason == cbReadOnlySynch) {
    const uint64_t delay = svl::vpi::ReadVpiTime(cb_data_p->time);
    if (delay == 0u) {
      ctx->kernel.ScheduleReadOnlySynch([ctx, cb_idx]() { ctx->FireOneCallback(cb_idx); });
    } else {
      ctx->kernel.ScheduleAfterDelay(delay, [ctx, cb_idx]() {
        ctx->kernel.ScheduleReadOnlySynch([ctx, cb_idx]() { ctx->FireOneCallback(cb_idx); });
      });
    }
  } else if (cb_data_p->reason == cbNextSimTime) {
    ctx->kernel.ScheduleNextSimTime([ctx, cb_idx]() { ctx->FireOneCallback(cb_idx); });
  }

  return raw;
}

PLI_INT32 vpi_remove_cb(vpiHandle cb_obj) {
  auto* ctx = svl::vpi::g_active_vpi;
  if (ctx == nullptr || cb_obj == nullptr) {
    return 0;
  }
  const auto* obj = static_cast<const svl::vpi::HandleObj*>(cb_obj);
  if (obj->kind == svl::vpi::HandleKind::kCallback && obj->index < ctx->callbacks.size()) {
    ctx->callbacks[obj->index].active = false;
    return 1;
  }
  return 0;
}

PLI_INT32 vpi_control(PLI_INT32 operation, ...) {
  auto* ctx = svl::vpi::g_active_vpi;
  if (ctx != nullptr && (operation == vpiFinish || operation == vpiStop || operation == 2)) {
    ctx->kernel.RequestFinish();
  }
  return 1;
}

PLI_INT32 vpi_free_object(vpiHandle object) {
  (void)object;
  return 1;
}

PLI_INT32 vpi_release_handle(vpiHandle object) {
  (void)object;
  return 1;
}

PLI_INT32 vpi_get_vlog_info(p_vpi_vlog_info vlog_info_p) {
  auto* ctx = svl::vpi::g_active_vpi;
  if (ctx == nullptr || vlog_info_p == nullptr) {
    return 0;
  }
  vlog_info_p->argc = 0;
  vlog_info_p->argv = nullptr;
  vlog_info_p->product = ctx->InternStr("svl");
  vlog_info_p->version = ctx->InternStr("0.6.0");
  return 1;
}

PLI_INT32 vpi_chk_error(p_vpi_error_info error_info_p) {
  if (error_info_p != nullptr) {
    std::memset(error_info_p, 0, sizeof(s_vpi_error_info));
  }
  return 0;
}

PLI_INT32 vpi_printf(const PLI_BYTE8* format, ...) {
  auto* ctx = svl::vpi::g_active_vpi;
  std::array<char, 1024> buf{};
  va_list ap;
  va_start(ap, format);
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
#endif
  const int n = std::vsnprintf(buf.data(), buf.size(), format, ap);
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
  va_end(ap);
  if (ctx != nullptr && n > 0) {
    ctx->vpi_log.append(buf.data(),
                        static_cast<size_t>(std::min<int>(n, static_cast<int>(buf.size() - 1))));
  }
  return n;
}

}  // extern "C"
