#include <dlfcn.h>
#include <fmt/format.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "vpi_internal.hpp"

namespace svpp::vpi {

namespace {

thread_local VpiSession::Impl* g_active_vpi = nullptr;

}  // namespace

VpiSession::Impl*& ActiveVpiImpl() noexcept {
  return g_active_vpi;
}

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

VpiSession::Impl::Impl(const ir::SimDesign& d, sim::Kernel& k) : design(d), kernel(k) {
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

VpiSession::Impl::~Impl() {
  if (!keep_libs_open) {
    for (void* lib : loaded_libs) {
      if (lib != nullptr) {
        ::dlclose(lib);
      }
    }
  }
}

char* VpiSession::Impl::InternStr(std::string s) {
  str_pool.push_back(std::move(s));
  return str_pool.back().data();
}

vpiHandle VpiSession::Impl::MakeConstIntHandle(int32_t val) {
  auto h = std::make_unique<HandleObj>();
  h->kind = HandleKind::kConstInt;
  h->const_int = val;
  vpiHandle raw = h.get();
  handles.push_back(std::move(h));
  return raw;
}

void VpiSession::Impl::FireOneCallback(size_t idx, const Logic4* val_override) {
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

void VpiSession::Impl::FireReason(PLI_INT32 reason) {
  const size_t n = callbacks.size();
  for (size_t i = 0; i < n; ++i) {
    if (callbacks[i].active && callbacks[i].reason == reason && callbacks[i].rtn != nullptr) {
      FireOneCallback(i);
    }
  }
}

void VpiSession::Impl::OnValueChange(uint64_t time, uint32_t delta, SignalId sig,
                                     const Logic4& value, ProcessId driver) {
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
    if (callbacks[i].active && callbacks[i].reason == cbValueChange && callbacks[i].obj == target &&
        callbacks[i].rtn != nullptr) {
      FireOneCallback(i, &value);
    }
  }
}

VpiSession::VpiSession(const ir::SimDesign& design, sim::Kernel& kernel)
    : impl_(std::make_unique<Impl>(design, kernel)) {
  RetainVpiAbiSymbols();
  ActiveVpiImpl() = impl_.get();
  kernel.SetPhaseHook(impl_.get());
}

VpiSession::~VpiSession() {
  impl_->kernel.SetPhaseHook(nullptr);
  if (ActiveVpiImpl() == impl_.get()) {
    ActiveVpiImpl() = nullptr;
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
  ActiveVpiImpl() = impl_.get();
  impl_->FireReason(cbStartOfSimulation);
  SVPP_ASSIGN_OR_RETURN(sim::RunResult res, impl_->kernel.Run());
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

}  // namespace svpp::vpi
