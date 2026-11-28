#include "svl/vpi/vpi.hpp"

#include <dlfcn.h>
#include <fmt/format.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cstdarg>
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
  kIterator,
  kCallback,
};

struct HandleObj {
  HandleKind kind = HandleKind::kScope;
  uint32_t index = 0;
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
  bool active = true;
};

}  // namespace

struct VpiSession::Impl final : public sim::PhaseHook {
  const ir::SimDesign& design;
  sim::Kernel& kernel;
  std::vector<std::unique_ptr<HandleObj>> handles;
  std::unordered_map<uint32_t, vpiHandle> scope_handles;
  std::unordered_map<uint32_t, vpiHandle> signal_handles;
  std::vector<RegisteredCb> callbacks;
  std::vector<void*> loaded_libs;
  std::deque<std::string> str_pool;
  std::deque<std::vector<s_vpi_vecval_vpi>> vec_pool;
  std::string vpi_log;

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
  }

  ~Impl() override {
    for (void* lib : loaded_libs) {
      if (lib != nullptr) {
        ::dlclose(lib);
      }
    }
  }

  char* InternStr(std::string s) {
    str_pool.push_back(std::move(s));
    return str_pool.back().data();
  }

  void FireReason(PLI_INT32 reason) {
    const size_t n = callbacks.size();
    for (size_t i = 0; i < n; ++i) {
      if (callbacks[i].active && callbacks[i].reason == reason && callbacks[i].rtn != nullptr) {
        s_vpi_time tm{};
        tm.type = vpiSimTime;
        const uint64_t now = kernel.CurrentTime();
        tm.high = static_cast<PLI_UINT32>(now >> 32u);
        tm.low = static_cast<PLI_UINT32>(now & 0xFFFF'FFFFu);
        s_cb_data cb{};
        cb.reason = reason;
        cb.cb_rtn = callbacks[i].rtn;
        cb.obj = callbacks[i].obj;
        cb.time = &tm;
        cb.user_data = callbacks[i].user_data;
        (void)callbacks[i].rtn(&cb);
      }
    }
  }

  void OnValueChange(uint64_t time, uint32_t delta, SignalId sig, const Logic4& value,
                     ProcessId driver) override {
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
        s_vpi_time tm{};
        tm.type = vpiSimTime;
        tm.high = static_cast<PLI_UINT32>(time >> 32u);
        tm.low = static_cast<PLI_UINT32>(time & 0xFFFF'FFFFu);
        s_vpi_value val{};
        val.format = vpiBinStrVal;
        val.value.str = InternStr(value.ToVcdBits());
        s_cb_data cb{};
        cb.reason = cbValueChange;
        cb.cb_rtn = callbacks[i].rtn;
        cb.obj = target;
        cb.time = &tm;
        cb.value = &val;
        cb.user_data = callbacks[i].user_data;
        (void)callbacks[i].rtn(&cb);
      }
    }
  }
};

namespace {

thread_local VpiSession::Impl* g_active_vpi = nullptr;

}  // namespace

VpiSession::VpiSession(const ir::SimDesign& design, sim::Kernel& kernel)
    : impl_(std::make_unique<Impl>(design, kernel)) {
  g_active_vpi = impl_.get();
  kernel.SetPhaseHook(impl_.get());
}

VpiSession::~VpiSession() {
  impl_->kernel.SetPhaseHook(nullptr);
  if (g_active_vpi == impl_.get()) {
    g_active_vpi = nullptr;
  }
}

Status VpiSession::LoadPlugin(const std::filesystem::path& plugin_path) {
  void* lib = ::dlopen(plugin_path.c_str(), RTLD_NOW | RTLD_LOCAL);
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

}  // namespace svl::vpi

// =============================================================================
// Standard IEEE 1800-2023 Annex K C ABI (`vpi_user.h`)
// =============================================================================

extern "C" {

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
  if (type == vpiModule && refHandle == nullptr) {
    for (const svl::ir::SimScope& sc : ctx->design.scopes) {
      if (!sc.parent.IsValid()) {
        iter->iter_items.push_back(ctx->scope_handles[static_cast<uint32_t>(sc.id.Index())]);
      }
    }
  } else if (refHandle != nullptr) {
    const auto* ref = static_cast<const svl::vpi::HandleObj*>(refHandle);
    if (ref->kind == svl::vpi::HandleKind::kScope && ref->index < ctx->design.scopes.size()) {
      const svl::ir::SimScope& sc = ctx->design.scopes[ref->index];
      if (type == vpiModule) {
        for (svl::ScopeId cid : sc.children) {
          iter->iter_items.push_back(ctx->scope_handles[static_cast<uint32_t>(cid.Index())]);
        }
      } else if (type == vpiNet || type == vpiReg || type == vpiPort) {
        for (svl::SignalId sid : sc.signals) {
          iter->iter_items.push_back(ctx->signal_handles[static_cast<uint32_t>(sid.Index())]);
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
  if (ctx == nullptr || object == nullptr) {
    return 0;
  }
  const auto* obj = static_cast<const svl::vpi::HandleObj*>(object);
  if (obj->kind == svl::vpi::HandleKind::kScope) {
    if (property == vpiType) {
      return vpiModule;
    }
    return 0;
  }
  if (obj->kind == svl::vpi::HandleKind::kSignal && obj->index < ctx->design.signals.size()) {
    const svl::ir::SimSignal& sig = ctx->design.signals[obj->index];
    if (property == vpiType) {
      return (sig.net_kind == svl::NetKind::kVar) ? vpiReg : vpiNet;
    }
    if (property == vpiSize) {
      return static_cast<PLI_INT32>(sig.width);
    }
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
  } else if (obj->kind == svl::vpi::HandleKind::kSignal &&
             obj->index < ctx->design.signals.size()) {
    const svl::ir::SimSignal& sig = ctx->design.signals[obj->index];
    if (property == vpiName) {
      return ctx->InternStr(sig.name);
    }
    if (property == vpiFullName) {
      return ctx->InternStr(sig.full_path);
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
  if (obj->kind != svl::vpi::HandleKind::kSignal || obj->index >= ctx->design.signals.size()) {
    return;
  }
  const svl::SignalId sid(obj->index);
  const svl::Logic4 lv = ctx->kernel.State().ReadEffective(sid).value_or(svl::Logic4::AllX(1));
  if (value_p->format == vpiIntVal) {
    value_p->value.integer = static_cast<PLI_INT32>(lv.ToU64().value_or(0));
  } else if (value_p->format == vpiBinStrVal) {
    std::string bits;
    bits.reserve(lv.Width());
    for (uint32_t i = lv.Width(); i-- > 0;) {
      bits.push_back(svl::Bit4ToChar(lv.Bit(i)));
    }
    value_p->value.str = ctx->InternStr(std::move(bits));
  } else if (value_p->format == vpiVectorVal) {
    const auto vw = lv.ValWords();
    const auto xz = lv.XzWords();
    std::vector<s_vpi_vecval_vpi> vec(vw.size());
    for (size_t i = 0; i < vw.size(); ++i) {
      vec[i].aval = vw[i] ^ xz[i];
      vec[i].bval = xz[i];
    }
    ctx->vec_pool.push_back(std::move(vec));
    value_p->value.vector = ctx->vec_pool.back().data();
  }
}

vpiHandle vpi_put_value(vpiHandle object, p_vpi_value value_p, p_vpi_time time_p, PLI_INT32 flags) {
  (void)time_p;
  auto* ctx = svl::vpi::g_active_vpi;
  if (ctx == nullptr || object == nullptr) {
    return nullptr;
  }
  const auto* obj = static_cast<const svl::vpi::HandleObj*>(object);
  if (obj->kind != svl::vpi::HandleKind::kSignal || obj->index >= ctx->design.signals.size()) {
    return nullptr;
  }
  const svl::SignalId sid(obj->index);
  const svl::ir::SimSignal& meta = ctx->design.signals[obj->index];

  if (flags == vpiReleaseFlag) {
    if (const auto r = ctx->kernel.MutableState().Release(sid); !r.has_value()) {
      return nullptr;
    }
    return object;
  }
  if (value_p == nullptr) {
    return nullptr;
  }

  svl::Logic4 lv = svl::Logic4::Zero(meta.width, meta.is_signed);
  if (value_p->format == vpiIntVal) {
    lv = svl::Logic4::FromI64(meta.width, value_p->value.integer, meta.is_signed);
  } else if (value_p->format == vpiBinStrVal && value_p->value.str != nullptr) {
    const std::string lit = fmt::format("{}'b{}", meta.width, value_p->value.str);
    if (auto parsed = svl::Logic4::ParseSvLiteral(lit); parsed.has_value()) {
      lv = parsed->Resize(meta.width, meta.is_signed);
    }
  }
  if (flags == vpiForceFlag) {
    if (const auto f = ctx->kernel.MutableState().Force(sid, lv); !f.has_value()) {
      return nullptr;
    }
  } else {
    if (const auto d = ctx->kernel.MutableState().Deposit(sid, lv); !d.has_value()) {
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
  auto h = std::make_unique<svl::vpi::HandleObj>();
  h->kind = svl::vpi::HandleKind::kCallback;
  h->index = static_cast<uint32_t>(ctx->callbacks.size());
  vpiHandle raw = h.get();
  ctx->handles.push_back(std::move(h));
  ctx->callbacks.push_back(svl::vpi::RegisteredCb{
      .handle = raw,
      .reason = cb_data_p->reason,
      .rtn = cb_data_p->cb_rtn,
      .obj = cb_data_p->obj,
      .user_data = cb_data_p->user_data,
      .active = true,
  });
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
  (void)operation;
  return 1;
}

PLI_INT32 vpi_free_object(vpiHandle object) {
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
  vlog_info_p->version = ctx->InternStr("0.5.0");
  return 1;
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
