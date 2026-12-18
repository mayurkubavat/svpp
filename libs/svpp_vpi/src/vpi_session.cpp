#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string_view>

#include "vpi_internal.hpp"

namespace svpp::vpi {

namespace {

thread_local VpiSession::Impl* g_active_vpi = nullptr;

bool IsOneShotReason(PLI_INT32 reason) noexcept {
  return reason == cbAfterDelay || reason == cbAtStartOfSimTime || reason == cbNBASynch ||
         reason == cbReadWriteSynch || reason == cbReadOnlySynch || reason == cbAtEndOfSimTime ||
         reason == cbNextSimTime || reason == cbStartOfSimulation || reason == cbEndOfSimulation;
}

void* DynOpen(const char* path, bool global) noexcept {
#ifdef _WIN32
  (void)global;
  return static_cast<void*>(::LoadLibraryA(path));
#else
  return ::dlopen(path, RTLD_NOW | (global ? RTLD_GLOBAL : RTLD_LOCAL));
#endif
}

void* DynSym(void* lib, const char* sym) noexcept {
#ifdef _WIN32
  return reinterpret_cast<void*>(::GetProcAddress(static_cast<HMODULE>(lib), sym));
#else
  return ::dlsym(lib, sym);
#endif
}

void DynClose(void* lib) noexcept {
#ifdef _WIN32
  ::FreeLibrary(static_cast<HMODULE>(lib));
#else
  ::dlclose(lib);
#endif
}

std::string DynError() {
#ifdef _WIN32
  return fmt::format("Win32 error {}", ::GetLastError());
#else
  const char* err = ::dlerror();
  return err != nullptr ? std::string(err) : std::string();
#endif
}

void SetEnvVar(const char* name, const char* value) noexcept {
#ifdef _WIN32
  (void)::_putenv_s(name, value);
#else
  (void)::setenv(name, value, 1);
#endif
}

void EraseCbFromVec(std::vector<uint32_t>& vec, uint32_t cb_idx) {
  std::erase(vec, cb_idx);
}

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

void FillVpiValue(const Logic4& lv, p_vpi_value value_p, bool is_real, VpiSession::Impl& ctx) {
  if (value_p->format == vpiObjTypeVal) {
    if (is_real) {
      value_p->format = vpiRealVal;
    } else {
      value_p->format = (lv.Width() == 1u) ? vpiScalarVal : vpiBinStrVal;
    }
  }

  switch (value_p->format) {
    case vpiIntVal:
      if (is_real) {
        const auto d = std::bit_cast<double>(lv.ToU64().value_or(0u));
        value_p->value.integer = static_cast<PLI_INT32>(d);
      } else {
        value_p->value.integer =
            static_cast<PLI_INT32>(lv.Resize(32, lv.IsSigned()).ToU64().value_or(0));
      }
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
      value_p->value.str = ctx.InternStr(std::move(bits));
      break;
    }
    case vpiOctStrVal: {
      std::string oct;
      const uint32_t ndigits = (lv.Width() + 2u) / 3u;
      oct.reserve(ndigits);
      for (uint32_t d = ndigits; d-- > 0;) {
        uint32_t val = 0;
        bool any_x = false;
        bool any_z = false;
        bool all_z = true;
        bool all_x = true;
        uint32_t bits_in_oct = 0;
        for (uint32_t k = 0; k < 3u; ++k) {
          const uint32_t bit = d * 3u + k;
          if (bit >= lv.Width()) {
            continue;
          }
          ++bits_in_oct;
          const Bit4 b = lv.Bit(bit);
          if (b == Bit4::kOne) {
            val |= (1u << k);
            all_z = false;
            all_x = false;
          } else if (b == Bit4::kZero) {
            all_z = false;
            all_x = false;
          } else if (b == Bit4::kZ) {
            any_z = true;
            all_x = false;
          } else {
            any_x = true;
            all_z = false;
          }
        }
        if (bits_in_oct == 0u) {
          oct.push_back('0');
        } else if (all_x) {
          oct.push_back('x');
        } else if (all_z) {
          oct.push_back('z');
        } else if (any_x) {
          oct.push_back('X');
        } else if (any_z) {
          oct.push_back('Z');
        } else {
          oct.push_back(static_cast<char>('0' + val));
        }
      }
      value_p->value.str = ctx.InternStr(std::move(oct));
      break;
    }
    case vpiHexStrVal: {
      std::string hex;
      const uint32_t nnib = (lv.Width() + 3u) / 4u;
      hex.reserve(nnib);
      for (uint32_t n = nnib; n-- > 0;) {
        uint32_t val = 0;
        bool any_x = false;
        bool any_z = false;
        bool all_z = true;
        bool all_x = true;
        uint32_t bits_in_nib = 0;
        for (uint32_t k = 0; k < 4u; ++k) {
          const uint32_t bit = n * 4u + k;
          if (bit >= lv.Width()) {
            continue;
          }
          ++bits_in_nib;
          const Bit4 b = lv.Bit(bit);
          if (b == Bit4::kOne) {
            val |= (1u << k);
            all_z = false;
            all_x = false;
          } else if (b == Bit4::kZero) {
            all_z = false;
            all_x = false;
          } else if (b == Bit4::kZ) {
            any_z = true;
            all_x = false;
          } else {
            any_x = true;
            all_z = false;
          }
        }
        if (bits_in_nib == 0u) {
          hex.push_back('0');
        } else if (all_x) {
          hex.push_back('x');
        } else if (all_z) {
          hex.push_back('z');
        } else if (any_x) {
          hex.push_back('X');
        } else if (any_z) {
          hex.push_back('Z');
        } else {
          constexpr std::string_view kHex = "0123456789abcdef";
          hex.push_back(kHex[val & 0xFu]);
        }
      }
      value_p->value.str = ctx.InternStr(std::move(hex));
      break;
    }
    case vpiDecStrVal: {
      if (is_real) {
        const auto d = std::bit_cast<double>(lv.ToU64().value_or(0u));
        value_p->value.str = ctx.InternStr(fmt::format("{}", d));
      } else if (lv.IsKnown()) {
        value_p->value.str = ctx.InternStr(fmt::format("{}", lv.ToU64().value_or(0)));
      } else {
        value_p->value.str = ctx.InternStr("x");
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
      value_p->value.vector = ctx.AllocVecBuf(std::move(vec));
      break;
    }
    case vpiRealVal: {
      if (is_real) {
        value_p->value.real = std::bit_cast<double>(lv.ToU64().value_or(0u));
      } else {
        value_p->value.real = static_cast<double>(lv.ToU64().value_or(0));
      }
      break;
    }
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
      value_p->value.str = ctx.InternStr(std::move(out));
      break;
    }
    default:
      break;
  }
}

Logic4 DecodeVpiValue(const p_vpi_value value_p, uint32_t width, bool is_signed, bool is_real) {
  if (value_p == nullptr) {
    return Logic4::Zero(width, is_signed);
  }
  switch (value_p->format) {
    case vpiIntVal:
      if (is_real) {
        const auto bits = std::bit_cast<uint64_t>(static_cast<double>(value_p->value.integer));
        return Logic4::FromU64(64u, bits, false);
      }
      return Logic4::FromI64(width, value_p->value.integer, is_signed);
    case vpiRealVal:
      if (is_real) {
        const auto bits = std::bit_cast<uint64_t>(value_p->value.real);
        return Logic4::FromU64(64u, bits, false);
      }
      return Logic4::FromI64(width, static_cast<int64_t>(value_p->value.real), is_signed);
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
  scope_param_handles.resize(design.scopes.size());
  scope_gen_arrays.resize(design.scopes.size());
  signal_in_gen_scope.assign(design.signals.size(), false);
  array_in_gen_scope.assign(design.arrays.size(), false);
  sig_vc_watchers.resize(design.signals.size());

  for (const ir::SimScope& sc : design.scopes) {
    const auto sc_idx = static_cast<uint32_t>(sc.id.Index());
    scope_handles[sc_idx] = AllocStatic(HandleKind::kScope, sc_idx);
    for (uint32_t p = 0; p < static_cast<uint32_t>(sc.localparams.size()); ++p) {
      vpiHandle raw_p = AllocStatic(HandleKind::kParameter, sc_idx, p);
      scope_param_handles[sc_idx].push_back(raw_p);
      param_by_path.emplace(sc.full_path + "." + sc.localparams[p].first, raw_p);
    }
  }
  for (const ir::SimSignal& sig : design.signals) {
    const auto sig_idx = static_cast<uint32_t>(sig.id.Index());
    signal_handles[sig_idx] = AllocStatic(HandleKind::kSignal, sig_idx);
  }
  for (const ir::SimArray& arr : design.arrays) {
    const auto arr_idx = static_cast<uint32_t>(arr.id.Index());
    array_handles[arr_idx] = AllocStatic(HandleKind::kArray, arr_idx);
  }
  BuildGenScopeHierarchy();
  kernel.SetVpiCheckpointHook(this);
  kernel.SetUvmHdlHook(this);
}

VpiSession::Impl::~Impl() {
  if (kernel.GetUvmHdlHook() == this) {
    kernel.SetUvmHdlHook(nullptr);
  }
  if (kernel.GetVpiCheckpointHook() == this) {
    kernel.SetVpiCheckpointHook(nullptr);
  }
  if (!keep_libs_open) {
    for (void* lib : loaded_libs) {
      if (lib != nullptr) {
        DynClose(lib);
      }
    }
  }
}

vpiHandle VpiSession::Impl::AllocStatic(HandleKind kind, uint32_t index, uint32_t sub_index) {
  HandleObj& obj = static_handles.emplace_back();
  obj.kind = kind;
  obj.index = index;
  obj.sub_index = sub_index;
  obj.is_static = true;
  obj.in_use = true;
  return &obj;
}

HandleObj* VpiSession::Impl::AllocTransient(HandleKind kind) {
  uint32_t slot = 0;
  if (!free_transient_slots.empty()) {
    slot = free_transient_slots.back();
    free_transient_slots.pop_back();
    HandleObj& obj = transient_pool[slot];
    const uint32_t next_gen = obj.generation + 1u;
    obj = HandleObj{};
    obj.kind = kind;
    obj.pool_slot = slot;
    obj.generation = next_gen;
    obj.is_static = false;
    obj.in_use = true;
    ++active_transient_handles;
    return &obj;
  }
  slot = static_cast<uint32_t>(transient_pool.size());
  HandleObj& obj = transient_pool.emplace_back();
  obj.kind = kind;
  obj.pool_slot = slot;
  obj.generation = 1u;
  obj.is_static = false;
  obj.in_use = true;
  ++active_transient_handles;
  return &obj;
}

void VpiSession::Impl::FreeTransient(vpiHandle raw) {
  if (raw == nullptr) {
    return;
  }
  auto* obj = static_cast<HandleObj*>(raw);
  if (obj->is_static || !obj->in_use) {
    return;
  }
  if (dispatch_depth > 0u) {
    obj->in_use = false;
    deferred_free_handles.push_back(obj->pool_slot);
    if (active_transient_handles > 0u) {
      --active_transient_handles;
    }
    return;
  }
  obj->in_use = false;
  obj->iter_items.clear();
  obj->iter_pos = 0;
  free_transient_slots.push_back(obj->pool_slot);
  if (active_transient_handles > 0u) {
    --active_transient_handles;
  }
}

void VpiSession::Impl::DrainDeferredFrees() {
  if (dispatch_depth > 0u) {
    return;
  }
  for (uint32_t cb_idx : deferred_free_cbs) {
    if (cb_idx < callbacks.size() && !callbacks[cb_idx].active) {
      free_cb_slots.push_back(cb_idx);
    }
  }
  deferred_free_cbs.clear();
  for (uint32_t slot : deferred_free_handles) {
    if (slot < transient_pool.size() && !transient_pool[slot].in_use) {
      transient_pool[slot].iter_items.clear();
      transient_pool[slot].iter_pos = 0;
      free_transient_slots.push_back(slot);
    }
  }
  deferred_free_handles.clear();
}

uint32_t VpiSession::Impl::AllocCallbackSlot() {
  if (!free_cb_slots.empty()) {
    const uint32_t idx = free_cb_slots.back();
    free_cb_slots.pop_back();
    const uint32_t next_gen = callbacks[idx].generation + 1u;
    callbacks[idx] = RegisteredCb{};
    callbacks[idx].generation = next_gen;
    callbacks[idx].active = true;
    ++active_callbacks;
    return idx;
  }
  const auto idx = static_cast<uint32_t>(callbacks.size());
  RegisteredCb& cb = callbacks.emplace_back();
  cb.generation = 1u;
  cb.active = true;
  ++active_callbacks;
  return idx;
}

void VpiSession::Impl::UnregisterWatcher(uint32_t cb_idx) {
  if (cb_idx >= callbacks.size()) {
    return;
  }
  const RegisteredCb& cb = callbacks[cb_idx];
  if (cb.reason == cbValueChange) {
    if (cb.watch_kind == HandleKind::kSignal || cb.watch_kind == HandleKind::kBitSelect ||
        cb.watch_kind == HandleKind::kStructMember) {
      if (cb.watch_primary < sig_vc_watchers.size()) {
        EraseCbFromVec(sig_vc_watchers[cb.watch_primary], cb_idx);
        if (sig_vc_watchers[cb.watch_primary].empty()) {
          last_watched_sig_val.erase(cb.watch_primary);
        }
      }
    } else if (cb.watch_kind == HandleKind::kArrayWord) {
      const uint64_t key = MakeArrayWatchKey(cb.watch_primary, cb.watch_secondary);
      if (auto it = arr_vc_watchers.find(key); it != arr_vc_watchers.end()) {
        EraseCbFromVec(it->second, cb_idx);
        if (it->second.empty()) {
          arr_vc_watchers.erase(it);
        }
      }
    }
  } else if (cb.reason == cbStartOfSimulation || cb.reason == cbEndOfSimulation) {
    EraseCbFromVec(lifecycle_cbs, cb_idx);
  } else if (cb.reason == cbForce || cb.reason == cbRelease) {
    EraseCbFromVec(force_release_cbs, cb_idx);
  }
}

void VpiSession::Impl::DeactivateCallback(uint32_t cb_idx, bool recycle_handle) {
  if (cb_idx >= callbacks.size() || !callbacks[cb_idx].active) {
    return;
  }
  UnregisterWatcher(cb_idx);
  vpiHandle h = callbacks[cb_idx].handle;
  callbacks[cb_idx].active = false;
  callbacks[cb_idx].handle = nullptr;
  callbacks[cb_idx].rtn = nullptr;
  if (active_callbacks > 0u) {
    --active_callbacks;
  }
  if (recycle_handle && h != nullptr) {
    FreeTransient(h);
  }
  if (dispatch_depth > 0u) {
    deferred_free_cbs.push_back(cb_idx);
  } else {
    free_cb_slots.push_back(cb_idx);
  }
}

char* VpiSession::Impl::InternStr(std::string s) {
  std::string& slot = str_ring[str_ring_pos];
  str_ring_pos = (str_ring_pos + 1u) % kStrRingSize;
  slot = std::move(s);
  return slot.data();
}

s_vpi_vecval_vpi* VpiSession::Impl::AllocVecBuf(std::vector<s_vpi_vecval_vpi> vec) {
  auto& slot = vec_ring[vec_ring_pos];
  vec_ring_pos = (vec_ring_pos + 1u) % kVecRingSize;
  slot = std::move(vec);
  return slot.data();
}

vpiHandle VpiSession::Impl::MakeConstIntHandle(int32_t val) {
  HandleObj* h = AllocTransient(HandleKind::kConstInt);
  h->const_int = val;
  return h;
}

void VpiSession::Impl::RecordError(PLI_INT32 level, std::string code, std::string msg) {
  has_error = true;
  error_level = level;
  error_code = std::move(code);
  error_msg = std::move(msg);
}

void VpiSession::Impl::RebuildVlogArgv() {
  vlog_argv_ptrs.clear();
  vlog_argv_ptrs.reserve(vlog_args.size());
  for (std::string& s : vlog_args) {
    vlog_argv_ptrs.push_back(s.data());
  }
}

void VpiSession::Impl::FireOneCallback(uint32_t idx, uint32_t expected_gen,
                                       const Logic4* val_override,
                                       const std::string* str_override) {
  if (idx >= callbacks.size()) {
    return;
  }
  const RegisteredCb& slot = callbacks[idx];
  if (!slot.active || slot.rtn == nullptr ||
      (expected_gen != 0u && slot.generation != expected_gen)) {
    return;
  }
  const PLI_INT32 reason = slot.reason;
  auto* rtn = slot.rtn;
  vpiHandle obj = slot.obj;
  PLI_BYTE8* udata = slot.user_data;
  const PLI_INT32 fmt_req = slot.value_format;
  const bool is_real_obj =
      (slot.watch_kind == HandleKind::kSignal && slot.watch_primary < design.signals.size() &&
       design.signals[slot.watch_primary].is_real);

  // One-shot timed / synch callbacks auto-deactivate & reclaim before invoking `cb_rtn`
  // per IEEE 1800 §38.36.
  ++dispatch_depth;
  if (IsOneShotReason(reason)) {
    DeactivateCallback(idx, /*recycle_handle=*/true);
  }

  s_vpi_time tm{};
  tm.type = vpiSimTime;
  const uint64_t now = kernel.CurrentTime();
  tm.high = static_cast<PLI_UINT32>(now >> 32u);
  tm.low = static_cast<PLI_UINT32>(now & 0xFFFF'FFFFu);
  tm.real = static_cast<double>(now);

  s_vpi_value val{};
  val.format = fmt_req;
  bool has_val = false;
  if (str_override != nullptr && fmt_req != vpiSuppressVal) {
    val.format = vpiStringVal;
    val.value.str = InternStr(*str_override);
    has_val = true;
  } else if (val_override != nullptr && fmt_req != vpiSuppressVal) {
    FillVpiValue(*val_override, &val, is_real_obj, *this);
    has_val = true;
  }

  s_cb_data cb{};
  cb.reason = reason;
  cb.cb_rtn = rtn;
  cb.obj = obj;
  cb.time = &tm;
  cb.value = has_val ? &val : nullptr;
  cb.user_data = udata;

  const bool prev_ro = in_read_only_synch;
  if (reason == cbReadOnlySynch || reason == cbAtEndOfSimTime) {
    in_read_only_synch = true;
  }
  (void)rtn(&cb);
  in_read_only_synch = prev_ro;

  --dispatch_depth;
  DrainDeferredFrees();
}

void VpiSession::Impl::FireReason(PLI_INT32 reason) {
  std::vector<std::pair<uint32_t, uint32_t>> snapshot;
  snapshot.reserve(lifecycle_cbs.size());
  for (uint32_t cb_idx : lifecycle_cbs) {
    if (cb_idx < callbacks.size() && callbacks[cb_idx].active &&
        callbacks[cb_idx].reason == reason && callbacks[cb_idx].rtn != nullptr) {
      snapshot.emplace_back(cb_idx, callbacks[cb_idx].generation);
    }
  }
  for (const auto& [cb_idx, gen] : snapshot) {
    FireOneCallback(cb_idx, gen);
  }
}

void VpiSession::Impl::FireSignalReason(PLI_INT32 reason, vpiHandle target,
                                        const Logic4* val_override) {
  std::vector<std::pair<uint32_t, uint32_t>> snapshot;
  snapshot.reserve(force_release_cbs.size());
  for (uint32_t cb_idx : force_release_cbs) {
    if (cb_idx < callbacks.size() && callbacks[cb_idx].active &&
        callbacks[cb_idx].reason == reason &&
        (callbacks[cb_idx].obj == nullptr || callbacks[cb_idx].obj == target) &&
        callbacks[cb_idx].rtn != nullptr) {
      snapshot.emplace_back(cb_idx, callbacks[cb_idx].generation);
    }
  }
  for (const auto& [cb_idx, gen] : snapshot) {
    FireOneCallback(cb_idx, gen, val_override);
  }
}

void VpiSession::Impl::OnValueChange(uint64_t time, uint32_t delta, SignalId sig,
                                     const Logic4& value, ProcessId driver) {
  if (prev_hook != nullptr) {
    prev_hook->OnValueChange(time, delta, sig, value, driver);
  }
  const auto sig_idx = static_cast<uint32_t>(sig.Index());
  if (sig_idx >= sig_vc_watchers.size() || sig_vc_watchers[sig_idx].empty()) {
    return;
  }
  std::optional<Logic4> prev_val;
  if (auto pit = last_watched_sig_val.find(sig_idx); pit != last_watched_sig_val.end()) {
    prev_val = pit->second;
    pit->second = value;
  }

  std::vector<std::pair<uint32_t, uint32_t>> snapshot;
  snapshot.reserve(sig_vc_watchers[sig_idx].size());
  for (uint32_t cb_idx : sig_vc_watchers[sig_idx]) {
    if (cb_idx < callbacks.size() && callbacks[cb_idx].active && callbacks[cb_idx].rtn != nullptr) {
      snapshot.emplace_back(cb_idx, callbacks[cb_idx].generation);
    }
  }

  const bool is_string_sig = (design.signals[sig_idx].hvl_kind == ir::HvlKind::kString);
  std::string str_val;
  if (is_string_sig) {
    str_val = kernel.ReadStringSignal(sig);
  }

  for (const auto& [cb_idx, gen] : snapshot) {
    if (cb_idx >= callbacks.size() || !callbacks[cb_idx].active ||
        callbacks[cb_idx].generation != gen) {
      continue;
    }
    const RegisteredCb& cb = callbacks[cb_idx];
    if (cb.watch_kind == HandleKind::kBitSelect) {
      const uint32_t bit_off = cb.watch_secondary;
      const Bit4 new_b = value.Bit(bit_off);
      if (prev_val.has_value() && prev_val->Bit(bit_off) == new_b) {
        continue;
      }
      Logic4 bit_lv = Logic4::Zero(1u, false);
      bit_lv.SetBit(0u, new_b);
      FireOneCallback(cb_idx, gen, &bit_lv);
    } else if (cb.watch_kind == HandleKind::kStructMember) {
      const auto& fields = design.signals[sig_idx].struct_fields;
      if (cb.watch_secondary >= fields.size()) {
        continue;
      }
      const ir::StructFieldInfo& fld = fields[cb.watch_secondary];
      const Logic4 new_f = ExtractBitSlice(value, fld.lsb_offset, fld.width, fld.is_signed);
      if (prev_val.has_value() &&
          ExtractBitSlice(*prev_val, fld.lsb_offset, fld.width, fld.is_signed) == new_f) {
        continue;
      }
      FireOneCallback(cb_idx, gen, &new_f);
    } else if (is_string_sig) {
      FireOneCallback(cb_idx, gen, nullptr, &str_val);
    } else {
      FireOneCallback(cb_idx, gen, &value);
    }
  }
}

void VpiSession::Impl::OnArrayValueChange(uint64_t time, uint32_t delta, ArrayId arr,
                                          uint32_t linear_idx, const Logic4& value,
                                          ProcessId driver) {
  if (prev_hook != nullptr) {
    prev_hook->OnArrayValueChange(time, delta, arr, linear_idx, value, driver);
  }
  const uint64_t key = MakeArrayWatchKey(static_cast<uint32_t>(arr.Index()), linear_idx);
  const auto hit = arr_vc_watchers.find(key);
  if (hit == arr_vc_watchers.end() || hit->second.empty()) {
    return;
  }
  std::vector<std::pair<uint32_t, uint32_t>> snapshot;
  snapshot.reserve(hit->second.size());
  for (uint32_t cb_idx : hit->second) {
    if (cb_idx < callbacks.size() && callbacks[cb_idx].active && callbacks[cb_idx].rtn != nullptr) {
      snapshot.emplace_back(cb_idx, callbacks[cb_idx].generation);
    }
  }
  for (const auto& [cb_idx, gen] : snapshot) {
    FireOneCallback(cb_idx, gen, &value);
  }
}

VpiSession::VpiSession(const ir::SimDesign& design, sim::Kernel& kernel)
    : impl_(std::make_unique<Impl>(design, kernel)) {
  RetainVpiAbiSymbols();
  ActiveVpiImpl() = impl_.get();
  impl_->prev_hook = kernel.GetPhaseHook();
  kernel.SetPhaseHook(impl_.get());
}

VpiSession::~VpiSession() {
  impl_->kernel.SetPhaseHook(impl_->prev_hook);
  if (ActiveVpiImpl() == impl_.get()) {
    ActiveVpiImpl() = nullptr;
  }
}

void VpiSession::SetVlogArgs(std::vector<std::string> args) {
  impl_->vlog_args = std::move(args);
  impl_->RebuildVlogArgv();
}

void VpiSession::SetProductVersion(std::string version) {
  impl_->product_version = std::move(version);
}

Status VpiSession::LoadPlugin(const std::filesystem::path& plugin_path, bool global_symbols) {
  RetainVpiAbiSymbols();
  // Support standard EDA `<lib_path>:<entry_symbol>` syntax (VCS/Xcelium convention).
  std::string raw_spec = plugin_path.string();
  std::string lib_str = raw_spec;
  std::string entry_sym;
  if (!std::filesystem::exists(plugin_path)) {
    const size_t colon = raw_spec.rfind(':');
    if (colon != std::string::npos && colon > 1u && colon + 1u < raw_spec.size()) {
      const std::string candidate = raw_spec.substr(0, colon);
      if (std::filesystem::exists(candidate)) {
        lib_str = candidate;
        entry_sym = raw_spec.substr(colon + 1u);
      }
    }
  }

  // When an external cocotb runner invokes `sv++ --vpi libcocotbvpi_*.so`, preload `LIBPYTHON_LOC`
  // with `RTLD_GLOBAL` and keep CPython resident so Python extensions resolve cleanly.
  const bool looks_like_cocotb =
      (lib_str.find("cocotb") != std::string::npos || lib_str.find("libgpi") != std::string::npos);
  if (looks_like_cocotb) {
    global_symbols = true;
    impl_->keep_libs_open = true;
    if (const char* libpy = std::getenv("LIBPYTHON_LOC");
        libpy != nullptr && libpy[0] != '\0' && std::filesystem::exists(libpy)) {
      (void)DynOpen(libpy, /*global=*/true);
    }
  }

  void* lib = DynOpen(lib_str.c_str(), global_symbols);
  if (lib == nullptr) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("failed to load VPI plugin '{}': {}", lib_str, DynError())));
  }
  impl_->loaded_libs.push_back(lib);

  using StartupFn = void (*)();
  if (!entry_sym.empty()) {
    void* fn = DynSym(lib, entry_sym.c_str());
    if (fn == nullptr) {
      return std::unexpected(Error::Make(
          ErrorCode::kRuntime,
          fmt::format("VPI plugin '{}' missing entry symbol '{}'", lib_str, entry_sym)));
    }
    reinterpret_cast<StartupFn>(fn)();
    return OkStatus();
  }

  void* sym = DynSym(lib, "vlog_startup_routines");
  if (sym == nullptr) {
    void* boot = DynSym(lib, "vlog_startup_routines_bootstrap");
    if (boot != nullptr) {
      reinterpret_cast<StartupFn>(boot)();
      return OkStatus();
    }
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
  // Export cocotb 2.x + 1.9.x GPI/PyGPI runtime environment variables before loading
  // `libcocotbvpi`.
  const std::string mod_str(test_module);
  SetEnvVar("COCOTB_TEST_MODULES", mod_str.c_str());
  SetEnvVar("MODULE", mod_str.c_str());
  const std::string libpy_str = env.libpython.string();
  const std::string pybin_str = env.python_bin.string();
  SetEnvVar("LIBPYTHON_LOC", libpy_str.c_str());
  SetEnvVar("PYGPI_PYTHON_BIN", pybin_str.c_str());
  if (!env.pygpi_entry.empty()) {
    SetEnvVar("PYGPI_ENTRY_POINT", env.pygpi_entry.c_str());
    const std::string gpi_users =
        !env.libpython.empty() ? (libpy_str + ";" + env.pygpi_entry) : env.pygpi_entry;
    SetEnvVar("GPI_USERS", gpi_users.c_str());
  }

  if (pythonpath.has_value()) {
    std::string pp = pythonpath->string();
    if (const char* cur = std::getenv("PYTHONPATH"); cur != nullptr && cur[0] != '\0') {
#ifdef _WIN32
      pp += ';';
#else
      pp += ':';
#endif
      pp += cur;
    }
    SetEnvVar("PYTHONPATH", pp.c_str());
  }

  // Keep CPython / libgpi resident for process lifetime (CPython cannot safely dlclose/reinit).
  impl_->keep_libs_open = true;
  if (!env.libpython.empty() && std::filesystem::exists(env.libpython)) {
    (void)DynOpen(libpy_str.c_str(), /*global=*/true);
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

size_t VpiSession::ActiveTransientHandleCount() const noexcept {
  return impl_->active_transient_handles;
}

size_t VpiSession::ActiveCallbackCount() const noexcept {
  return impl_->active_callbacks;
}

Result<CocotbEnv> DiscoverCocotbEnv(std::optional<std::filesystem::path> python_override) {
  std::vector<std::filesystem::path> candidates;
  if (python_override.has_value()) {
    candidates.push_back(*python_override);
  } else {
    if (const char* env_py = std::getenv("PYGPI_PYTHON_BIN"); env_py != nullptr && env_py[0] != 0) {
      candidates.emplace_back(env_py);
    }
    candidates.emplace_back("python3");
    candidates.emplace_back("/opt/miniconda3/bin/python3");
  }

  // Version-adaptive probe: supports cocotb 2.x (`cocotb_tools.config`) AND falls back to
  // cocotb 1.9.x (`cocotb.config`) for legacy pyuvm 3.x environments.
  constexpr const char* kProbe =
      "import os, sys, cocotb, find_libpython\n"
      "ver = getattr(cocotb, '__version__', '')\n"
      "is_1x = 0\n"
      "try:\n"
      "    import cocotb_tools.config as c\n"
      "    pygpi = str(c.pygpi_entry_point())\n"
      "except ImportError:\n"
      "    import cocotb.config as c\n"
      "    is_1x = 1\n"
      "    pygpi = ''\n"
      "vpi = os.environ.get('SVPP_VPI_LIB', '')\n"
      "if not vpi:\n"
      "    for sim in ('dsim', 'modelsim', 'icarus'):\n"
      "        try:\n"
      "            p = str(c.lib_name_path('vpi', sim))\n"
      "            if os.path.exists(p):\n"
      "                vpi = p\n"
      "                break\n"
      "        except Exception:\n"
      "            pass\n"
      "print('VER=' + ver)\n"
      "print('IS1X=' + str(is_1x))\n"
      "print('VPI=' + vpi)\n"
      "print('LIBS=' + str(getattr(c, 'libs_dir', '')))\n"
      "print('LIBPYTHON=' + str(find_libpython.find_libpython() or ''))\n"
      "print('PYGPI=' + pygpi)\n";

  for (const auto& py : candidates) {
    std::string out;
#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = nullptr;
    HANDLE wr = nullptr;
    if (!::CreatePipe(&rd, &wr, &sa, 0)) {
      continue;
    }
    (void)::SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = ::GetStdHandle(STD_ERROR_HANDLE);
    si.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    std::string cmdline = fmt::format("\"{}\" -c \"{}\"", py.string(), kProbe);
    const BOOL ok = ::CreateProcessA(nullptr, cmdline.data(), nullptr, nullptr, TRUE,
                                     CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    ::CloseHandle(wr);
    if (!ok) {
      ::CloseHandle(rd);
      continue;
    }
    std::array<char, 512> buf{};
    DWORD nread = 0;
    while (::ReadFile(rd, buf.data(), static_cast<DWORD>(buf.size()), &nread, nullptr) &&
           nread > 0) {
      out.append(buf.data(), static_cast<size_t>(nread));
    }
    ::CloseHandle(rd);
    (void)::WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 1;
    (void)::GetExitCodeProcess(pi.hProcess, &exit_code);
    ::CloseHandle(pi.hProcess);
    ::CloseHandle(pi.hThread);
    if (exit_code != 0) {
      continue;
    }
#else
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
#endif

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
      if (line.starts_with("VER=")) {
        env.cocotb_version = std::string(line.substr(4));
      } else if (line.starts_with("IS1X=")) {
        env.is_cocotb_1x = (line.substr(5) == "1");
      } else if (line.starts_with("VPI=")) {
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
      Error::Make(ErrorCode::kIo, "cocotb (2.x or 1.9.x) Python environment not found on host"));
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
  RetainUvmHdlSymbols();
}

}  // namespace svpp::vpi
